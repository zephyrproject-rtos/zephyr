/**
 * Copyright 2023-2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 *
 * @file nxp_wifi_drv.c
 * Shim layer between wifi driver connection manager and zephyr
 * Wi-Fi L2 layer
 */

#define DT_DRV_COMPAT nxp_wifi

#include <zephyr/net/ethernet.h>
#include <zephyr/net/dns_resolve.h>
#include <zephyr/device.h>
#include <zephyr/drivers/wuc.h>
#include <soc.h>
#include <ethernet/eth_stats.h>
#include <zephyr/logging/log.h>

#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi_utils.h>
#ifdef CONFIG_PM_DEVICE
#include <zephyr/pm/device.h>
#ifdef CONFIG_PM_MCUX_GPC
#include <fsl_gpc.h>
#endif
#endif
#ifdef CONFIG_WIFI_NM
#include <zephyr/net/wifi_nm.h>
#endif

LOG_MODULE_REGISTER(nxp_wifi, CONFIG_WIFI_LOG_LEVEL);

#include "nxp_wifi_drv.h"

/*******************************************************************************
 * Definitions
 ******************************************************************************/
#ifdef CONFIG_NXP_WIFI_TC_RELOCATE
#define NXP_WIFI_SET_FUNC_ATTR __ramfunc
#else
#define NXP_WIFI_SET_FUNC_ATTR
#endif

#ifdef CONFIG_NXP_RW610
#define IMU_IRQ_N        DT_INST_IRQ_BY_IDX(0, 0, irq)
#define IMU_IRQ_P        DT_INST_IRQ_BY_IDX(0, 0, priority)
#define IMU_WAKEUP_IRQ_N DT_INST_IRQ_BY_IDX(0, 1, irq)
#define IMU_WAKEUP_IRQ_P DT_INST_IRQ_BY_IDX(0, 1, priority)
#endif
/*******************************************************************************
 * Variables
 ******************************************************************************/
static int s_nxp_wifi_State = NXP_WIFI_NOT_INITIALIZED;
static bool s_nxp_wifi_StaConnected;
#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT
static bool s_nxp_wifi_UapActivated;
#endif
static struct k_event s_nxp_wifi_SyncEvent;

static struct nxp_wifi_dev nxp_wifi0; /* static instance */

static struct wlan_network nxp_wlan_network;
#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT
static struct wlan_network nxp_wlan_uap_network;
#endif

#if defined(CONFIG_NXP_WIFI_SOFTAP_SUPPORT) && !defined(CONFIG_WIFI_NM_HOSTAPD_AP)
static char uap_ssid[IEEEtypes_SSID_SIZE + 1];
#endif

extern struct interface g_mlan;
#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT
extern struct interface g_uap;
#endif
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
extern struct interface g_wfd;
#endif

/*
 * NXP_WIFI_NETIF_COUNT: total number of net_if instances
 * Must match exactly the number of NET_DEVICE_INIT_INSTANCE()
 * registrations that are compiled in.
 *
 * Combinations:
 *   STA only                          -> 1
 *   STA + SoftAP                      -> 2
 *   STA + P2P (no SoftAP)             -> 2
 *   STA + SoftAP + P2P                -> 3
 */
#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P) && defined(CONFIG_NXP_WIFI_SOFTAP_SUPPORT)
#define NXP_WIFI_NETIF_COUNT 3
#elif defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P) || defined(CONFIG_NXP_WIFI_SOFTAP_SUPPORT)
#define NXP_WIFI_NETIF_COUNT 2
#else
#define NXP_WIFI_NETIF_COUNT 1
#endif

static atomic_t s_netif_init_count = ATOMIC_INIT(0);

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
extern const rtos_wpa_supp_dev_ops wpa_supp_ops;
#endif

#ifdef CONFIG_PM_DEVICE
extern int is_hs_handshake_done;
extern int wlan_host_sleep_state;
extern bool skip_hs_handshake;
extern void wlan_hs_handshake_cfg(bool skip);
#endif

static int nxp_wifi_recv(struct net_if *iface, struct net_pkt *pkt);

/*******************************************************************************
 * Prototypes
 ******************************************************************************/
#ifdef CONFIG_NXP_WIFI_STA_AUTO_CONN
static void nxp_wifi_auto_connect(void);
#endif

/* Callback Function passed to WLAN Connection Manager. The callback function
 * gets called when there are WLAN Events that need to be handled by the
 * application.
 */
int nxp_wifi_wlan_event_callback(enum wlan_event_reason reason, void *data)
{
	int ret;
#ifndef CONFIG_WIFI_NM_WPA_SUPPLICANT
	struct wlan_ip_config addr;
	char ssid[IEEEtypes_SSID_SIZE + 1];
	char ip[16];
#endif
	static int auth_fail;
#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT
	wlan_uap_client_disassoc_t *disassoc_resp = data;
	wlan_uap_client_event_t *client_event;
	struct net_in_addr dhcps_addr4;
	struct net_in_addr base_addr;
	struct net_in_addr netmask_addr;
	struct wifi_ap_sta_info ap_sta_info = { 0 };
	sta_node *con_sta_info;
#endif
	enum wlan_bss_type bss_type;
	struct net_if *iface = NULL;

	LOG_DBG("WLAN: received event %d", reason);

	if (s_nxp_wifi_State >= NXP_WIFI_INITIALIZED) {
		/* Do not replace the current set of events  */
		k_event_post(&s_nxp_wifi_SyncEvent, NXP_WIFI_EVENT_BIT(reason));
	}

	switch (reason) {
	case WLAN_REASON_INITIALIZED:
		LOG_DBG("WLAN initialized");

#ifdef CONFIG_NET_INTERFACE_NAME
		ret = net_if_set_name(g_mlan.netif, "ml");
		if (ret < 0) {
			LOG_ERR("Failed to set STA nxp_wlan_network interface name");
			return 0;
		}
#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT
		ret = net_if_set_name(g_uap.netif, "ua");
		if (ret < 0) {
			LOG_ERR("Failed to set uAP nxp_wlan_network interface name");
			return 0;
		}
#endif
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
		ret = net_if_set_name(g_wfd.netif, "wf");
		if (ret < 0) {
			LOG_ERR("Failed to set WFD nxp_wlan_network interface name");
			return 0;
		}
#endif
#endif

#ifdef CONFIG_NXP_WIFI_STA_AUTO_CONN
		nxp_wifi_auto_connect();
#endif
		break;
	case WLAN_REASON_INITIALIZATION_FAILED:
		LOG_ERR("WLAN: initialization failed");
		break;
	case WLAN_REASON_AUTH_SUCCESS:
#ifndef CONFIG_WIFI_NM_WPA_SUPPLICANT
		net_if_dormant_off(g_mlan.netif);
#endif
		LOG_DBG("WLAN: authenticated to nxp_wlan_network");
		break;
	case WLAN_REASON_ASSOC_SUCCESS:
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
		bss_type = (enum wlan_bss_type)(uintptr_t)data;
		iface = net_get_if_by_bss_type(bss_type);
		if (iface == NULL) {
			LOG_ERR("Invalid bss type");
			break;
		}
		net_if_dormant_off(iface);
#endif
		LOG_DBG("WLAN: associated to nxp_wlan_network");
#ifdef CONFIG_NET_STATISTICS_WIFI
		g_mlan.stats.sta_mgmt.beacons_rx = 0;
		g_mlan.stats.sta_mgmt.beacons_miss = 0;
#endif
		break;
	case WLAN_REASON_SUCCESS:
		LOG_DBG("WLAN: connected to nxp_wlan_network");
#ifndef CONFIG_WIFI_NM_WPA_SUPPLICANT
		ret = wlan_get_address(&addr);
		if (ret != WM_SUCCESS) {
			LOG_ERR("failed to get IP address");
			return 0;
		}

		net_inet_ntoa(addr.ipv4.address, ip);

		ret = wlan_get_current_network_ssid(ssid);
		if (ret != WM_SUCCESS) {
			LOG_ERR("Failed to get External AP nxp_wlan_network ssid");
			return 0;
		}

		LOG_DBG("Connected to following BSS:");
		LOG_DBG("SSID = [%s]", ssid);
		if (addr.ipv4.address != 0U) {
			LOG_DBG("IPv4 Address: [%s]", ip);
		}
#ifdef CONFIG_NXP_WIFI_IPV6
		ARRAY_FOR_EACH(addr.ipv6, i) {
			if ((addr.ipv6[i].addr_state == NET_ADDR_TENTATIVE) ||
			    (addr.ipv6[i].addr_state == NET_ADDR_PREFERRED)) {
				LOG_DBG("IPv6 Address: %-13s:\t%s (%s)",
					ipv6_addr_type_to_desc(
						(struct net_ipv6_config *)&addr.ipv6[i]),
					ipv6_addr_addr_to_desc(
						(struct net_ipv6_config *)&addr.ipv6[i]),
					ipv6_addr_state_to_desc(addr.ipv6[i].addr_state));
			}
		}
		LOG_DBG("");
#endif
#endif
		auth_fail = 0;
		s_nxp_wifi_StaConnected = true;
		wifi_mgmt_raise_connect_result_event(g_mlan.netif, 0);
		break;
	case WLAN_REASON_CONNECT_FAILED:
		net_if_dormant_on(g_mlan.netif);
		LOG_WRN("WLAN: connect failed");
		wifi_mgmt_raise_connect_result_event(g_mlan.netif, WIFI_STATUS_CONN_FAIL);
		break;
	case WLAN_REASON_NETWORK_NOT_FOUND:
		net_if_dormant_on(g_mlan.netif);
		LOG_WRN("WLAN: nxp_wlan_network not found");
		wifi_mgmt_raise_connect_result_event(g_mlan.netif, WIFI_STATUS_CONN_AP_NOT_FOUND);
		break;
	case WLAN_REASON_NETWORK_AUTH_FAILED:
		LOG_WRN("WLAN: nxp_wlan_network authentication failed");
		auth_fail++;
		if (auth_fail >= 3) {
			LOG_WRN("Authentication Failed. Disconnecting ... ");
			wlan_disconnect();
			auth_fail = 0;
		}
		net_if_dormant_on(g_mlan.netif);
		wifi_mgmt_raise_connect_result_event(g_mlan.netif, WIFI_STATUS_CONN_WRONG_PASSWORD);
		break;
	case WLAN_REASON_ADDRESS_SUCCESS:
		LOG_DBG("wlan_network mgr: DHCP new lease");
		break;
	case WLAN_REASON_ADDRESS_FAILED:
		LOG_WRN("failed to obtain an IP address");
		break;
	case WLAN_REASON_USER_DISCONNECT:
		net_if_dormant_on(g_mlan.netif);
		LOG_DBG("disconnected");
		auth_fail = 0;
		s_nxp_wifi_StaConnected = false;
		wifi_mgmt_raise_disconnect_result_event(g_mlan.netif, 0);
		break;
	case WLAN_REASON_LINK_LOST:
		net_if_dormant_on(g_mlan.netif);
		LOG_WRN("WLAN: link lost");
		break;
	case WLAN_REASON_DISCONNECTED:
		bss_type = (enum wlan_bss_type)(uintptr_t)data;
		iface = net_get_if_by_bss_type(bss_type);
		if (iface == NULL) {
			LOG_ERR("Invalid bss type");
			break;
		}
		net_if_dormant_on(iface);
		LOG_DBG("WLAN: deauth leaving");
		break;
	case WLAN_REASON_CHAN_SWITCH:
		LOG_DBG("WLAN: channel switch");
		break;
#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT
	case WLAN_REASON_UAP_SUCCESS:
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
		bss_type = (enum wlan_bss_type)(uintptr_t)data;
#else
		bss_type = WLAN_BSS_TYPE_UAP;
#endif
		iface = net_get_if_by_bss_type(bss_type);
		if (iface == NULL) {
			LOG_ERR("Invalid bss type");
			break;
		}
		if (bss_type == WLAN_BSS_TYPE_UAP) {
			LOG_DBG("WLAN: UAP Started");
#ifndef CONFIG_WIFI_NM_HOSTAPD_AP
			ret = wlan_get_current_uap_network_ssid(uap_ssid);
			if (ret != WM_SUCCESS) {
				LOG_ERR("Failed to get Soft AP nxp_wlan_network ssid");
				return 0;
			}

			LOG_DBG("Soft AP \"%s\" started successfully", uap_ssid);
#endif
			if (net_addr_pton(NET_AF_INET, CONFIG_NXP_WIFI_SOFTAP_IP_ADDRESS,
			    &dhcps_addr4) < 0) {
				LOG_ERR("Invalid CONFIG_NXP_WIFI_SOFTAP_IP_ADDRESS");
				return 0;
			}
			net_if_ipv4_addr_add(iface, &dhcps_addr4, NET_ADDR_MANUAL, 0);
			net_if_ipv4_set_gw(iface, &dhcps_addr4);

			if (net_addr_pton(NET_AF_INET, CONFIG_NXP_WIFI_SOFTAP_IP_MASK,
			    &netmask_addr) < 0) {
				LOG_ERR("Invalid CONFIG_NXP_WIFI_SOFTAP_IP_MASK");
				return 0;
			}
			net_if_ipv4_set_netmask_by_addr(iface, &dhcps_addr4, &netmask_addr);
			net_if_dormant_off(iface);

			if (net_addr_pton(NET_AF_INET, CONFIG_NXP_WIFI_SOFTAP_IP_BASE,
			    &base_addr) < 0) {
				LOG_ERR("Invalid CONFIG_NXP_WIFI_SOFTAP_IP_BASE");
				return 0;
			}
		}
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
		else if (bss_type == WLAN_BSS_TYPE_WIFIDIRECT) {
			LOG_DBG("WLAN: GO Started");
			if (net_addr_pton(NET_AF_INET, CONFIG_NXP_WIFI_P2P_IP_ADDRESS,
			    &dhcps_addr4) < 0) {
				LOG_ERR("Invalid CONFIG_NXP_WIFI_P2P_IP_ADDRESS");
				return 0;
			}
			net_if_ipv4_addr_add(iface, &dhcps_addr4, NET_ADDR_MANUAL, 0);
			net_if_ipv4_set_gw(iface, &dhcps_addr4);

			if (net_addr_pton(NET_AF_INET, CONFIG_NXP_WIFI_P2P_IP_MASK,
			    &netmask_addr) < 0) {
				LOG_ERR("Invalid CONFIG_NXP_WIFI_P2P_IP_MASK");
				return 0;
			}
			net_if_ipv4_set_netmask_by_addr(iface, &dhcps_addr4, &netmask_addr);
			net_if_dormant_off(iface);

			if (net_addr_pton(NET_AF_INET, CONFIG_NXP_WIFI_P2P_IP_BASE,
			    &base_addr) < 0) {
				LOG_ERR("Invalid CONFIG_NXP_WIFI_P2P_IP_BASE");
				return 0;
			}
		}
#endif

#ifdef CONFIG_NXP_WIFI_SOFTAP_DHCP_SERVER
		if (net_dhcpv4_server_start(iface, &base_addr) < 0) {
			LOG_ERR("DHCP Server start failed");
			return 0;
		}

		LOG_DBG("DHCP Server started successfully");
#endif
		s_nxp_wifi_UapActivated = true;
#ifndef CONFIG_WIFI_NM_HOSTAPD_AP
		wifi_mgmt_raise_ap_enable_result_event(iface, WIFI_STATUS_AP_SUCCESS);
#endif
		break;
	case WLAN_REASON_UAP_CLIENT_ASSOC:
		con_sta_info = (sta_node *)data;

		if (con_sta_info->is_11n_enabled) {
			ap_sta_info.link_mode = WIFI_4;
		} else {
			if (con_sta_info->bandmode == BAND_B) {
				ap_sta_info.link_mode = WIFI_1;
			} else {
				uint32_t ap_channel = 0;

				(void)wlan_get_uap_channel(&ap_channel);
				if (ap_channel > 14) {
					ap_sta_info.link_mode = WIFI_2;
				} else {
					ap_sta_info.link_mode = WIFI_3;
				}
			}
		}
#ifdef CONFIG_NXP_WIFI_11AC
		if (con_sta_info->is_11ac_enabled) {
			ap_sta_info.link_mode = WIFI_5;
		}
#endif
#ifdef CONFIG_NXP_WIFI_11AX
		if (con_sta_info->is_11ax_enabled) {
			ap_sta_info.link_mode = WIFI_6;
		}
#endif

#ifdef CONFIG_NXP_WIFI_11AX_TWT
		IEEEtypes_HECap_t sta_he_cap = con_sta_info->he_cap;
		uint8_t sta_twt_cap = sta_he_cap.he_mac_cap[0];

		ap_sta_info.twt_capable = sta_twt_cap & HE_MAC_CAP_TWT_REQ_SUPPORT ? true : false;
#endif

		memcpy(ap_sta_info.mac, con_sta_info->mac_addr, WIFI_MAC_ADDR_LEN);
		ap_sta_info.mac_length  = WIFI_MAC_ADDR_LEN;

		wifi_mgmt_raise_ap_sta_connected_event(g_uap.netif, &ap_sta_info);
		LOG_DBG("WLAN: UAP a Client Associated");
		LOG_DBG("Client => ");
		print_mac((const char *)con_sta_info->mac_addr);
		LOG_DBG("Associated with Soft AP");
		break;
	case WLAN_REASON_UAP_CLIENT_CONN:
		client_event = (wlan_uap_client_event_t *)data;
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
		if (client_event->bss_type == WLAN_BSS_TYPE_WIFIDIRECT) {
			LOG_DBG("WLAN: P2P GO a Client Connected");
			LOG_DBG("Client => ");
			print_mac((const char *)client_event->mac);
			LOG_DBG("Connected with P2P GO");
		} else {
#endif
			LOG_DBG("WLAN: UAP a Client Connected");
			LOG_DBG("Client => ");
			print_mac((const char *)client_event->mac);
			LOG_DBG("Connected with Soft AP");
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
		}
#endif
		break;
	case WLAN_REASON_UAP_CLIENT_DISSOC:
		memcpy(ap_sta_info.mac, disassoc_resp->sta_addr, WIFI_MAC_ADDR_LEN);
		wifi_mgmt_raise_ap_sta_disconnected_event(g_uap.netif, &ap_sta_info);

		LOG_DBG("WLAN: UAP a Client Dissociated:");
		LOG_DBG(" Client MAC => ");
		print_mac((const char *)(disassoc_resp->sta_addr));
		LOG_DBG(" Reason code => ");
		LOG_DBG("%d", disassoc_resp->reason_code);
		break;
	case WLAN_REASON_UAP_STOPPED:
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
		bss_type = (enum wlan_bss_type)(uintptr_t)data;
#else
		bss_type = WLAN_BSS_TYPE_UAP;
#endif
		iface = net_get_if_by_bss_type(bss_type);
		if (iface == NULL) {
			LOG_ERR("Invalid bss type");
			break;
		}

		net_if_dormant_on(iface);

		if (bss_type == WLAN_BSS_TYPE_UAP) {
			LOG_DBG("WLAN: UAP Stopped");
			if (net_addr_pton(NET_AF_INET, CONFIG_NXP_WIFI_SOFTAP_IP_ADDRESS,
				  &dhcps_addr4) < 0) {
				LOG_ERR("Invalid CONFIG_NXP_WIFI_SOFTAP_IP_ADDRESS");
			} else {
				net_if_ipv4_addr_rm(iface, &dhcps_addr4);
			}
		}
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
		else if (bss_type == WLAN_BSS_TYPE_WIFIDIRECT) {
			LOG_DBG("WLAN: GO Stopped");
			if (net_addr_pton(NET_AF_INET, CONFIG_NXP_WIFI_P2P_IP_ADDRESS,
				  &dhcps_addr4) < 0) {
				LOG_ERR("Invalid CONFIG_NXP_WIFI_P2P_IP_ADDRESS");
			} else {
				net_if_ipv4_addr_rm(iface, &dhcps_addr4);
			}
		}
#endif
#ifdef CONFIG_NXP_WIFI_SOFTAP_DHCP_SERVER
		net_dhcpv4_server_stop(iface);
		LOG_DBG("DHCP Server stopped successfully");
#endif
		s_nxp_wifi_UapActivated = false;
#ifndef CONFIG_WIFI_NM_HOSTAPD_AP
		wifi_mgmt_raise_ap_disable_result_event(iface, WIFI_STATUS_AP_SUCCESS);
#endif
		wlan_uap_bandcfg_recfg();
		break;
#endif
	case WLAN_REASON_PS_ENTER:
		LOG_DBG("WLAN: PS_ENTER");
		break;
	case WLAN_REASON_PS_EXIT:
		LOG_DBG("WLAN: PS EXIT");
		break;
#ifdef CONFIG_NXP_WIFI_SUBSCRIBE_EVENT_SUPPORT
	case WLAN_REASON_RSSI_HIGH:
	case WLAN_REASON_SNR_LOW:
	case WLAN_REASON_SNR_HIGH:
	case WLAN_REASON_MAX_FAIL:
	case WLAN_REASON_BEACON_MISSED:
	case WLAN_REASON_DATA_RSSI_LOW:
	case WLAN_REASON_DATA_RSSI_HIGH:
	case WLAN_REASON_DATA_SNR_LOW:
	case WLAN_REASON_DATA_SNR_HIGH:
	case WLAN_REASON_LINK_QUALITY:
	case WLAN_REASON_PRE_BEACON_LOST:
		break;
#endif
	case WLAN_REASON_FW_HANG:
	case WLAN_REASON_FW_RESET:
		LOG_DBG("WLAN: FW hang");
		break;
#ifdef CONFIG_NXP_WIFI_BG_SCAN
	case WLAN_REASON_BGSCAN_NETWORK_NOT_FOUND:
		LOG_WRN("WLAN: could not find the network in background scan");
		break;
#endif
	default:
		LOG_WRN("WLAN: Unknown Event: %d", reason);
	}
	return 0;
}

static int nxp_wifi_cpu_reset(uint8_t enable)
{
	int err = 0;
#if DT_NODE_HAS_PROP(DT_DRV_INST(0), sd_gpios)
	const int reset_assert_ms = 100;
	const int reset_release_ms = 300;

	struct gpio_dt_spec sdio_reset = GPIO_DT_SPEC_GET(DT_DRV_INST(0), sd_gpios);

#if DT_NODE_HAS_PROP(DT_DRV_INST(0), pwr_gpios)
	struct gpio_dt_spec pwr_gpios = GPIO_DT_SPEC_GET(DT_DRV_INST(0), pwr_gpios);
#endif

#if DT_NODE_HAS_PROP(DT_DRV_INST(0), ext1_pwren_gpios)
	struct gpio_dt_spec ext1_pwren = GPIO_DT_SPEC_GET(DT_DRV_INST(0), ext1_pwren_gpios);

	if (!gpio_is_ready_dt(&ext1_pwren)) {
		LOG_ERR("Error: failed to configure ext1_pwren %s pin %d",
			ext1_pwren.port->name, ext1_pwren.pin);
		return -EIO;
	}

	err = gpio_pin_configure_dt(&ext1_pwren, GPIO_OUTPUT);
	if (err) {
		LOG_ERR("Error %d: failed to configure ext1_pwren %s pin %d", err,
			ext1_pwren.port->name, ext1_pwren.pin);
		return err;
	}

	if (enable) {
		/* Enable VPCIe_3V3 power to M.2 module before PD_N */
		err = gpio_pin_set_dt(&ext1_pwren, 1);
		if (err) {
			LOG_ERR("Error %d: failed to set ext1_pwren %s pin %d", err,
				ext1_pwren.port->name, ext1_pwren.pin);
			return err;
		}
		k_sleep(K_MSEC(100));
	} else {
		err = gpio_pin_set_dt(&ext1_pwren, 0);
		if (err) {
			LOG_ERR("Error %d: failed to clear ext1_pwren %s pin %d", err,
				ext1_pwren.port->name, ext1_pwren.pin);
			return err;
		}
	}
#endif

	if (!gpio_is_ready_dt(&sdio_reset)) {
		LOG_ERR("Error: failed to configure sdio_reset %s pin %d", sdio_reset.port->name,
				sdio_reset.pin);
		return -EIO;
	}

	err = gpio_pin_configure_dt(&sdio_reset, GPIO_OUTPUT_INACTIVE);
	if (err) {
		LOG_ERR("Error %d: failed to configure sdio_reset %s pin %d", err,
				sdio_reset.port->name, sdio_reset.pin);
		return err;
	}

#if DT_NODE_HAS_PROP(DT_DRV_INST(0), pwr_gpios)
	if (!gpio_is_ready_dt(&pwr_gpios)) {
		LOG_ERR("Error: failed to configure pwr_gpios %s pin %d", pwr_gpios.port->name,
				pwr_gpios.pin);
		return -EIO;
	}

	err = gpio_pin_configure_dt(&pwr_gpios, GPIO_OUTPUT_INACTIVE);
	if (err) {
		LOG_ERR("Error %d: failed to configure pwr_gpios %s pin %d", err,
				pwr_gpios.port->name, pwr_gpios.pin);
		return err;
	}
#endif

	if (enable) {
		/* Assert reset first. For GPIO_ACTIVE_LOW this drives the line low. */
		err = gpio_pin_set_dt(&sdio_reset, 1);
		if (err) {
			return err;
		}
		k_sleep(K_MSEC(reset_assert_ms));

		/* Release reset. For GPIO_ACTIVE_LOW this drives the line high. */
		err = gpio_pin_set_dt(&sdio_reset, 0);
		if (err) {
			return err;
		}

#if DT_NODE_HAS_PROP(DT_DRV_INST(0), pwr_gpios)
		/* Set power gpio pin as active  */
		err = gpio_pin_set_dt(&pwr_gpios, 1);
		if (err) {
			return err;
		}
#endif

		/* Hold time after reset release before first SDIO command. */
		k_sleep(K_MSEC(reset_release_ms));
	} else {
		/* Keep module in reset when disabled. */
		err = gpio_pin_set_dt(&sdio_reset, 1);
		if (err) {
			return err;
		}

#if DT_NODE_HAS_PROP(DT_DRV_INST(0), pwr_gpios)
		/* Set power gpio pin as inactive */
		err = gpio_pin_set_dt(&pwr_gpios, 0);
		if (err) {
			return err;
		}
#endif

		k_sleep(K_MSEC(reset_assert_ms));
	}
#endif

	return err;
}

static int nxp_wifi_wlan_init(void)
{
	int status = NXP_WIFI_RET_SUCCESS;
	int ret;

	if (s_nxp_wifi_State != NXP_WIFI_NOT_INITIALIZED) {
		status = NXP_WIFI_RET_FAIL;
	}

	if (status == NXP_WIFI_RET_SUCCESS) {
		k_event_init(&s_nxp_wifi_SyncEvent);
	}

	ret = nxp_wifi_cpu_reset(true);

	if ((status == NXP_WIFI_RET_SUCCESS) && (ret == 0)) {
		ret = wlan_init(wlan_fw_bin, wlan_fw_bin_len);
		if (ret != WM_SUCCESS) {
			status = NXP_WIFI_RET_FAIL;
		}
	}

	if (status != NXP_WIFI_RET_SUCCESS) {
		return -1;
	}

	s_nxp_wifi_State = NXP_WIFI_INITIALIZED;

	nxp_wifi_internal_register_rx_cb(nxp_wifi_recv);

	return 0;
}

static int nxp_wifi_wlan_start(void)
{
	int status = NXP_WIFI_RET_SUCCESS;
	int ret;
	uint32_t syncBit;

	if (s_nxp_wifi_State != NXP_WIFI_INITIALIZED) {
		status = NXP_WIFI_RET_NOT_READY;
	}

	if (status == NXP_WIFI_RET_SUCCESS) {
		k_event_clear(&s_nxp_wifi_SyncEvent, NXP_WIFI_SYNC_INIT_GROUP);

		ret = wlan_start(nxp_wifi_wlan_event_callback);
		if (ret != WM_SUCCESS) {
			status = NXP_WIFI_RET_FAIL;
		}
	}

	if (status == NXP_WIFI_RET_SUCCESS) {
		syncBit = k_event_wait(&s_nxp_wifi_SyncEvent, NXP_WIFI_SYNC_INIT_GROUP, false,
				       NXP_WIFI_SYNC_TIMEOUT_MS);
		k_event_clear(&s_nxp_wifi_SyncEvent, NXP_WIFI_SYNC_INIT_GROUP);
		if (syncBit & NXP_WIFI_EVENT_BIT(WLAN_REASON_INITIALIZED)) {
			status = NXP_WIFI_RET_SUCCESS;
		} else if (syncBit & NXP_WIFI_EVENT_BIT(WLAN_REASON_INITIALIZATION_FAILED)) {
			status = NXP_WIFI_RET_FAIL;
		} else {
			status = NXP_WIFI_RET_TIMEOUT;
		}
	}

	if (status != NXP_WIFI_RET_SUCCESS) {
		return -1;
	}

	s_nxp_wifi_State = NXP_WIFI_STARTED;

	/* Initialize device as dormant */
	net_if_dormant_on(g_mlan.netif);

	/* L1 network layer (physical layer) is up */
	net_eth_carrier_on(g_mlan.netif);

#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT
	/* Initialize device as dormant */
	net_if_dormant_on(g_uap.netif);

	/* L1 network layer (physical layer) is up */
	net_eth_carrier_on(g_uap.netif);
#endif

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
	/* Initialize device as dormant */
	net_if_dormant_on(g_wfd.netif);

	/* L1 network layer (physical layer) is up */
	net_eth_carrier_on(g_wfd.netif);
#endif

	return 0;
}

/**
 * Called from each iface_api.init callback.
 * Defers nxp_wifi_wlan_start() until all NXP_WIFI_NETIF_COUNT callbacks
 * have run and every .netif pointer is set.
 */
static void nxp_wifi_start_if_all_ready(void)
{
	if (atomic_inc(&s_netif_init_count) + 1 < NXP_WIFI_NETIF_COUNT) {
		return; /* still waiting for remaining _init() callbacks */
	}

	/* All .netif pointers are now valid — safe to start wlan. */
	if (s_nxp_wifi_State == NXP_WIFI_NOT_INITIALIZED) {
		int ret = nxp_wifi_wlan_init();

		if (ret) {
			LOG_ERR("wlan initialization failed");
			return;
		}
		ret = nxp_wifi_wlan_start();
		if (ret) {
			LOG_ERR("wlan start failed");
		}
	}
}

#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT

static int nxp_wifi_start_ap(const struct device *dev,
			     struct net_if *iface __unused,
			     struct wifi_connect_req_params *params)
{
	int status = NXP_WIFI_RET_SUCCESS;
	int ret;
	struct interface *if_handle = (struct interface *)&g_uap;
	struct ipv4_config *ap_addr4 = &nxp_wlan_uap_network.ip.ipv4;

	if (if_handle->state.interface != WLAN_BSS_TYPE_UAP) {
		LOG_ERR("Wi-Fi not in uAP mode");
		return -EIO;
	}

	if ((s_nxp_wifi_State != NXP_WIFI_STARTED) || (s_nxp_wifi_UapActivated != false)) {
		status = NXP_WIFI_RET_NOT_READY;
	}

	if (status == NXP_WIFI_RET_SUCCESS) {
		if ((params->ssid_length == 0) || (params->ssid_length > IEEEtypes_SSID_SIZE)) {
			status = NXP_WIFI_RET_BAD_PARAM;
		}
	}

	if (status == NXP_WIFI_RET_SUCCESS) {
		wlan_remove_network(nxp_wlan_uap_network.name);

		wlan_initialize_uap_network(&nxp_wlan_uap_network);

		memcpy(nxp_wlan_uap_network.name, NXP_WIFI_UAP_NETWORK_NAME,
		       strlen(NXP_WIFI_UAP_NETWORK_NAME));

		memcpy(nxp_wlan_uap_network.ssid, params->ssid, params->ssid_length);
		nxp_wlan_uap_network.ssid_protection = params->ssid_protection;

		if (params->channel == WIFI_CHANNEL_ANY) {
			nxp_wlan_uap_network.channel = 0;
		} else {
			nxp_wlan_uap_network.channel = params->channel;
		}

		if (nxp_wlan_uap_network.channel == 0) {
			nxp_wlan_uap_network.acs_band =
				(params->band == WIFI_FREQ_BAND_5_GHZ) ? 1 : 0;
		}

		if (params->mfp == WIFI_MFP_REQUIRED) {
			nxp_wlan_uap_network.security.mfpc = true;
			nxp_wlan_uap_network.security.mfpr = true;
		} else if (params->mfp == WIFI_MFP_OPTIONAL) {
			nxp_wlan_uap_network.security.mfpc = true;
			nxp_wlan_uap_network.security.mfpr = false;
		}

		if (params->security == WIFI_SECURITY_TYPE_NONE) {
			nxp_wlan_uap_network.security.type = WLAN_SECURITY_NONE;
		}
#if defined(CONFIG_NXP_WIFI_OWE)
		else if (params->security == WIFI_SECURITY_TYPE_OWE) {
			nxp_wlan_uap_network.security.type = WLAN_SECURITY_OWE_ONLY;
			nxp_wlan_uap_network.security.key_mgmt = WLAN_KEY_MGMT_OWE;
		}
#endif
		else if (params->security == WIFI_SECURITY_TYPE_PSK) {
			nxp_wlan_uap_network.security.type = WLAN_SECURITY_WPA2;
			nxp_wlan_uap_network.security.psk_len = params->psk_length;
			strncpy(nxp_wlan_uap_network.security.psk, params->psk, params->psk_length);
		} else if (params->security == WIFI_SECURITY_TYPE_PSK_SHA256) {
			nxp_wlan_uap_network.security.type = WLAN_SECURITY_WPA2;
			nxp_wlan_uap_network.security.key_mgmt = WLAN_KEY_MGMT_PSK_SHA256;
			nxp_wlan_uap_network.security.psk_len = params->psk_length;
			strncpy(nxp_wlan_uap_network.security.psk, params->psk, params->psk_length);
		} else if (params->security == WIFI_SECURITY_TYPE_SAE) {
			nxp_wlan_uap_network.security.type = WLAN_SECURITY_WPA3_SAE;
			nxp_wlan_uap_network.security.password_len = params->sae_password_length;
			strncpy(nxp_wlan_uap_network.security.password, params->sae_password,
				params->sae_password_length);
		} else if (params->security == WIFI_SECURITY_TYPE_SAE_H2E) {
			nxp_wlan_uap_network.security.type = WLAN_SECURITY_WPA3_SAE;
			nxp_wlan_uap_network.security.pwe_derivation = 1;
			nxp_wlan_uap_network.security.password_len = params->sae_password_length;
			strncpy(nxp_wlan_uap_network.security.password, params->sae_password,
				params->sae_password_length);
		} else if (params->security == WIFI_SECURITY_TYPE_SAE_AUTO) {
			nxp_wlan_uap_network.security.type = WLAN_SECURITY_WPA3_SAE;
			nxp_wlan_uap_network.security.pwe_derivation = 2;
			nxp_wlan_uap_network.security.password_len = params->sae_password_length;
			strncpy(nxp_wlan_uap_network.security.password, params->sae_password,
				params->sae_password_length);
		} else if (params->security == WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL) {
			nxp_wlan_uap_network.security.type = WLAN_SECURITY_WPA2_WPA3_SAE_MIXED;
			nxp_wlan_uap_network.security.psk_len = params->psk_length;
			strncpy(nxp_wlan_uap_network.security.psk, params->psk, params->psk_length);
			nxp_wlan_uap_network.security.password_len = params->psk_length;
			strncpy(nxp_wlan_uap_network.security.password, params->psk,
				params->psk_length);
		} else {
			status = NXP_WIFI_RET_BAD_PARAM;
		}
	}

	if (status != NXP_WIFI_RET_SUCCESS) {
		LOG_ERR("Failed to enable Wi-Fi AP mode");
		return -EAGAIN;
	}

	if (params->ignore_broadcast_ssid != 0) {
		wlan_uap_set_hidden_ssid(params->ignore_broadcast_ssid);
	}

	if (params->bandwidth == 0) {
		params->bandwidth = WIFI_FREQ_BANDWIDTH_20MHZ;
	}

	switch (params->bandwidth) {
	case WIFI_FREQ_BANDWIDTH_20MHZ:
	case WIFI_FREQ_BANDWIDTH_40MHZ:
	case WIFI_FREQ_BANDWIDTH_80MHZ:
		ret = wlan_uap_set_bandwidth(params->bandwidth);
		if (ret != WM_SUCCESS) {
			LOG_ERR("Bandwidth is not supported");
			return -EAGAIN;
		}
		break;
	default:
		LOG_ERR("Invalid bandwidth");
		return -EAGAIN;
	}

	if (net_addr_pton(NET_AF_INET, CONFIG_NXP_WIFI_SOFTAP_IP_ADDRESS, &ap_addr4->address) < 0) {
		LOG_ERR("Invalid CONFIG_NXP_WIFI_SOFTAP_IP_ADDRESS");
		return -ENOENT;
	}
	ap_addr4->gw = ap_addr4->address;

	if (net_addr_pton(NET_AF_INET, CONFIG_NXP_WIFI_SOFTAP_IP_MASK, &ap_addr4->netmask) < 0) {
		LOG_ERR("Invalid CONFIG_NXP_WIFI_SOFTAP_IP_MASK");
		return -ENOENT;
	}

	nxp_wlan_uap_network.beacon_period = NXP_WIFI_SAP_BEACON_PERIOD_DEFAULT;
	nxp_wlan_uap_network.dtim_period = NXP_WIFI_SAP_DTIM_PERIOD_DEFAULT;

	ret = wlan_add_network(&nxp_wlan_uap_network);
	if (ret != WM_SUCCESS) {
		status = NXP_WIFI_RET_FAIL;
	}

	ret = wlan_start_network(nxp_wlan_uap_network.name);
	if (ret != WM_SUCCESS) {
		wlan_remove_network(nxp_wlan_uap_network.name);
		status = NXP_WIFI_RET_FAIL;
	}

	return 0;
}

static int nxp_wifi_stop_ap(const struct device *dev, struct net_if *iface __unused)
{
	int status = NXP_WIFI_RET_SUCCESS;
	int ret;
	struct interface *if_handle = (struct interface *)&g_uap;

	if (if_handle->state.interface != WLAN_BSS_TYPE_UAP) {
		LOG_ERR("Wi-Fi not in uAP mode");
		return -EIO;
	}

	if ((s_nxp_wifi_State != NXP_WIFI_STARTED) || (s_nxp_wifi_UapActivated != true)) {
		status = NXP_WIFI_RET_NOT_READY;
	}

	if (status == NXP_WIFI_RET_SUCCESS) {
		ret = wlan_stop_network(NXP_WIFI_UAP_NETWORK_NAME);
		if (ret != WM_SUCCESS) {
			status = NXP_WIFI_RET_FAIL;
		}
	}

	if (status != NXP_WIFI_RET_SUCCESS) {
		LOG_ERR("Failed to disable Wi-Fi AP mode");
		return -EAGAIN;
	}

	return 0;
}

static int nxp_wifi_ap_config_params(const struct device *dev,
				     struct net_if *iface __unused,
				     struct wifi_ap_config_params *params)
{
	int status = NXP_WIFI_RET_SUCCESS;
	int ret = WM_SUCCESS;
	interface_t *if_handle = (interface_t *)dev->data;

	if (if_handle->state.interface != WLAN_BSS_TYPE_UAP) {
		LOG_ERR("Wi-Fi not in uAP mode");
		return -EIO;
	}

	if (s_nxp_wifi_State != NXP_WIFI_STARTED) {
		status = NXP_WIFI_RET_NOT_READY;
	}

	if (status == NXP_WIFI_RET_SUCCESS) {
		if (params->type & WIFI_AP_CONFIG_PARAM_MAX_INACTIVITY) {
			ret = wlan_uap_set_sta_ageout_timer(params->max_inactivity * 10);
			if (ret != WM_SUCCESS) {
				status = NXP_WIFI_RET_FAIL;
				LOG_ERR("Failed to set maximum inactivity duration for stations");
			} else {
				LOG_INF("Set maximum inactivity duration for stations: %d (s)",
					params->max_inactivity);
			}
		}

		if (params->type & WIFI_AP_CONFIG_PARAM_MAX_NUM_STA) {
			ret = wlan_set_uap_max_clients(params->max_num_sta);
			if (ret != WM_SUCCESS) {
				status = NXP_WIFI_RET_FAIL;
				LOG_ERR("Failed to set maximum number of stations");
			} else {
				LOG_INF("Set maximum number of stations: %d", params->max_num_sta);
			}
		}

		if (params->type & WIFI_AP_CONFIG_PARAM_BANDWIDTH) {
			ret = wlan_uap_set_bandwidth(params->bandwidth);
			if (ret != WM_SUCCESS) {
				status = NXP_WIFI_RET_FAIL;
				LOG_ERR("Bandwidth is not supported");
			} else {
				LOG_INF("Set  Wi-Fi AP bandwidth: %d", params->bandwidth);
			}
		}
	}

	if (status != NXP_WIFI_RET_SUCCESS) {
		return -EAGAIN;
	}

	return 0;
}
#endif

static int nxp_wifi_process_results(unsigned int count)
{
#ifndef CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS_ONLY
	struct wlan_scan_result scan_result = {0};
	struct wifi_scan_result res = {0};
#endif
#ifdef CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS
	struct wifi_raw_scan_result *raw_res = NULL;
	size_t frame_len = 0;
	uint32_t freq = 0;
	int8_t rssi = 0;
#endif

	if (!count) {
		LOG_DBG("No Wi-Fi AP found");
		goto out;
	}

	if (g_mlan.max_bss_cnt) {
		count = g_mlan.max_bss_cnt > count ? count : g_mlan.max_bss_cnt;
	}

#ifdef CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS
	/* First pass: emit raw scan result events */
	for (int i = 0; i < count; i++) {
		raw_res = k_malloc(sizeof(*raw_res));
		if (raw_res == NULL) {
			LOG_ERR("Failed to alloc raw scan result");
			break;
		}
		memset(raw_res, 0, sizeof(*raw_res));

		if (wlan_get_scan_raw_frame(i, raw_res->data,
					    sizeof(raw_res->data),
					    &frame_len, &freq, &rssi) != 0) {
			k_free(raw_res);
			continue;
		}

		raw_res->frame_length = (int)frame_len;
		raw_res->frequency = (unsigned short)freq;
		raw_res->rssi = rssi;

		wifi_mgmt_raise_raw_scan_result_event(g_mlan.netif, raw_res);

		k_free(raw_res);
		k_yield();
	}
#endif /* CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS */

#ifndef CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS_ONLY
	/* Second pass: emit normal scan result events */
	for (int i = 0; i < count; i++) {
		wlan_get_scan_result(i, &scan_result);

		memset(&res, 0, sizeof(struct wifi_scan_result));

		memcpy(res.mac, scan_result.bssid, WIFI_MAC_ADDR_LEN);
		res.mac_length = WIFI_MAC_ADDR_LEN;
		res.ssid_length = scan_result.ssid_len;
		strncpy(res.ssid, scan_result.ssid, scan_result.ssid_len);

		res.rssi = -scan_result.rssi;
		res.channel = scan_result.channel;
		res.band = wifi_utils_chan_to_band(scan_result.channel);

		res.security = WIFI_SECURITY_TYPE_NONE;

		if (scan_result.wpa2_entp) {
			res.security = WIFI_SECURITY_TYPE_EAP;
		}
		if (scan_result.wpa2) {
			res.security = WIFI_SECURITY_TYPE_PSK;
		}
		if (scan_result.wpa2_sha256) {
			res.security = WIFI_SECURITY_TYPE_PSK_SHA256;
		}
		if (scan_result.wpa3_sae) {
			res.security = WIFI_SECURITY_TYPE_SAE;
		}

#if defined(CONFIG_NXP_WIFI_OWE)
		if (scan_result.owe) {
			res.security = WIFI_SECURITY_TYPE_OWE;
		}
#endif

		if (scan_result.wpa3_entp) {
			res.wpa3_ent_type = WIFI_WPA3_ENTERPRISE_ONLY;
			res.security = WIFI_SECURITY_TYPE_EAP;
		} else if (scan_result.wpa3_1x_sha256) {
			res.wpa3_ent_type = WIFI_WPA3_ENTERPRISE_SUITEB;
			res.security = WIFI_SECURITY_TYPE_EAP;
		} else if (scan_result.wpa3_1x_sha384) {
			res.wpa3_ent_type = WIFI_WPA3_ENTERPRISE_SUITEB_192;
			res.security = WIFI_SECURITY_TYPE_EAP;
		}

		if (scan_result.ap_mfpr) {
			res.mfp = WIFI_MFP_REQUIRED;
		} else if (scan_result.ap_mfpc) {
			res.mfp = WIFI_MFP_OPTIONAL;
		}

		if (g_mlan.scan_cb) {
			g_mlan.scan_cb(g_mlan.netif, 0, &res);

			/* ensure notifications get delivered */
			k_yield();
		}
	}
#endif /* !CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS_ONLY */

out:
	/* report end of scan event */
	if (g_mlan.scan_cb) {
		g_mlan.scan_cb(g_mlan.netif, 0, NULL);
	}

	g_mlan.scan_cb = NULL;

	return WM_SUCCESS;
}

static int nxp_wifi_scan(const struct device *dev,
			 struct net_if *iface __unused,
			 struct wifi_scan_params *params,
			 scan_result_cb_t cb)
{
	int ret;
	struct interface *if_handle = (struct interface *)dev->data;
	wlan_scan_params_v2_t wlan_scan_params_v2 = {0};
	uint8_t i = 0;

	if (if_handle->state.interface != WLAN_BSS_TYPE_STA) {
		LOG_ERR("Wi-Fi not in station mode");
		return -EIO;
	}

	if (s_nxp_wifi_State != NXP_WIFI_STARTED) {
		LOG_ERR("Wi-Fi not started status %d", s_nxp_wifi_State);
		return -EBUSY;
	}

	if (g_mlan.scan_cb != NULL) {
		LOG_WRN("Scan callback in progress");
		return -EINPROGRESS;
	}

	g_mlan.scan_cb = cb;

	if (params == NULL) {
		goto do_scan;
	}

	g_mlan.max_bss_cnt = params->max_bss_cnt;

	if (params->bands & (1 << WIFI_FREQ_BAND_6_GHZ)) {
		LOG_ERR("Wi-Fi band 6 GHz not supported");
		g_mlan.scan_cb = NULL;
		return -EIO;
	}
#if (CONFIG_WIFI_MGMT_SCAN_SSID_FILT_MAX > 0)
	if (params->ssids[0]) {
		strncpy(wlan_scan_params_v2.ssid[0], params->ssids[0], WIFI_SSID_MAX_LEN);
		wlan_scan_params_v2.ssid[0][WIFI_SSID_MAX_LEN - 1] = 0;
	}

#if (CONFIG_WIFI_MGMT_SCAN_SSID_FILT_MAX > 1)
	if (params->ssids[1]) {
		strncpy(wlan_scan_params_v2.ssid[1], params->ssids[1], WIFI_SSID_MAX_LEN);
		wlan_scan_params_v2.ssid[1][WIFI_SSID_MAX_LEN - 1] = 0;
	}
#endif
#endif

#ifdef CONFIG_WIFI_MGMT_SCAN_CHAN_MAX_MANUAL

	for (i = 0; i < WIFI_MGMT_SCAN_CHAN_MAX_MANUAL && params->band_chan[i].channel; i++) {
		if (params->scan_type == WIFI_SCAN_TYPE_ACTIVE) {
			wlan_scan_params_v2.chan_list[i].scan_type = MLAN_SCAN_TYPE_ACTIVE;
			wlan_scan_params_v2.chan_list[i].scan_time = params->dwell_time_active;
		} else {
			wlan_scan_params_v2.chan_list[i].scan_type = MLAN_SCAN_TYPE_PASSIVE;
			wlan_scan_params_v2.chan_list[i].scan_time = params->dwell_time_passive;
		}

		wlan_scan_params_v2.chan_list[i].chan_number =
			(uint8_t)(params->band_chan[i].channel);
	}
#endif

	wlan_scan_params_v2.num_channels = i;

	/* Propagate scan type for full-band scans where no explicit
	 * channel list is provided and the loop above is skipped.
	 */
	if (i == 0U) {
		if (params->scan_type == WIFI_SCAN_TYPE_PASSIVE) {
			wlan_scan_params_v2.chan_list[0].scan_type =
				MLAN_SCAN_TYPE_PASSIVE;
			wlan_scan_params_v2.chan_list[0].scan_time =
				params->dwell_time_passive;
		} else {
			wlan_scan_params_v2.chan_list[0].scan_type =
				MLAN_SCAN_TYPE_ACTIVE;
			wlan_scan_params_v2.chan_list[0].scan_time =
				params->dwell_time_active;
		}
	}

	if (params->bands & (1 << WIFI_FREQ_BAND_2_4_GHZ)) {
		wlan_scan_params_v2.chan_list[0].radio_type = 0 | BAND_SPECIFIED;
	}
#ifdef CONFIG_NXP_WIFI_5GHz_SUPPORT
	if (params->bands & (1 << WIFI_FREQ_BAND_5_GHZ)) {
		if (wlan_scan_params_v2.chan_list[0].radio_type & BAND_SPECIFIED) {
			wlan_scan_params_v2.chan_list[0].radio_type = 0;
		} else {
			wlan_scan_params_v2.chan_list[0].radio_type = 1 | BAND_SPECIFIED;
		}
	}
#else
	if (params->bands & (1 << WIFI_FREQ_BAND_5_GHZ)) {
		LOG_ERR("Wi-Fi band 5Hz not supported");
		g_mlan.scan_cb = NULL;
		return -EIO;
	}
#endif

do_scan:
	wlan_scan_params_v2.cb = nxp_wifi_process_results;

	ret = wlan_scan_with_opt(wlan_scan_params_v2);
	if (ret != WM_SUCCESS) {
		LOG_ERR("Failed to start Wi-Fi scanning");
		g_mlan.scan_cb = NULL;
		return -EAGAIN;
	}

	return 0;
}

static int nxp_wifi_version(const struct device *dev __unused,
			    struct net_if *iface __unused,
			    struct wifi_version *params)
{
	int status = NXP_WIFI_RET_SUCCESS;

	if (s_nxp_wifi_State != NXP_WIFI_STARTED) {
		status = NXP_WIFI_RET_NOT_READY;
	}

	if (status != NXP_WIFI_RET_SUCCESS) {
		LOG_ERR("Failed to get Wi-Fi driver/firmware version");
		return -EAGAIN;
	}

	params->drv_version = WLAN_DRV_VERSION;

	params->fw_version = wlan_get_firmware_version_ext();

	return 0;
}

static int nxp_wifi_connect(const struct device *dev,
			    struct net_if *iface,
			    struct wifi_connect_req_params *params)
{
	int status = NXP_WIFI_RET_SUCCESS;
	int ret;
	struct interface *if_handle = (struct interface *)dev->data;

	if (s_nxp_wifi_State != NXP_WIFI_STARTED) {
		LOG_ERR("Wi-Fi not started");
		wifi_mgmt_raise_connect_result_event(iface, -1);
		return -EALREADY;
	}

	if (if_handle->state.interface != WLAN_BSS_TYPE_STA) {
		LOG_ERR("Wi-Fi not in station mode");
		wifi_mgmt_raise_connect_result_event(iface, -1);
		return -EIO;
	}

	if ((params->ssid_length == 0) || (params->ssid_length > IEEEtypes_SSID_SIZE)) {
		status = NXP_WIFI_RET_BAD_PARAM;
	}

	if (status == NXP_WIFI_RET_SUCCESS) {
		wlan_disconnect();

		wlan_remove_network(nxp_wlan_network.name);

		wlan_initialize_sta_network(&nxp_wlan_network);

		memcpy(nxp_wlan_network.name, NXP_WIFI_STA_NETWORK_NAME,
		       strlen(NXP_WIFI_STA_NETWORK_NAME));

		memcpy(nxp_wlan_network.ssid, params->ssid, params->ssid_length);

		nxp_wlan_network.ssid_specific = 1;

		nxp_wlan_network.ssid_protection = params->ssid_protection;

		if (params->channel == WIFI_CHANNEL_ANY) {
			nxp_wlan_network.channel = 0;
		} else {
			nxp_wlan_network.channel = params->channel;
			nxp_wlan_network.chan_list[0] = params->channel;
			nxp_wlan_network.chan_list_len = 1;
		}

		if (params->mfp == WIFI_MFP_REQUIRED) {
			nxp_wlan_network.security.mfpc = true;
			nxp_wlan_network.security.mfpr = true;
		} else if (params->mfp == WIFI_MFP_OPTIONAL) {
			nxp_wlan_network.security.mfpc = true;
			nxp_wlan_network.security.mfpr = false;
		}

		if (params->security == WIFI_SECURITY_TYPE_NONE) {
			nxp_wlan_network.security.type = WLAN_SECURITY_NONE;
		}
#if defined(CONFIG_NXP_WIFI_OWE)
		else if (params->security == WIFI_SECURITY_TYPE_OWE) {
			nxp_wlan_network.security.type = WLAN_SECURITY_OWE_ONLY;
			nxp_wlan_network.security.key_mgmt = WLAN_KEY_MGMT_OWE;
		}
#endif
		else if (params->security == WIFI_SECURITY_TYPE_PSK) {
			nxp_wlan_network.security.type = WLAN_SECURITY_WPA2;
			nxp_wlan_network.security.psk_len = params->psk_length;
			strncpy(nxp_wlan_network.security.psk, params->psk, params->psk_length);
		} else if (params->security == WIFI_SECURITY_TYPE_PSK_SHA256) {
			nxp_wlan_network.security.type = WLAN_SECURITY_WPA2;
			nxp_wlan_network.security.key_mgmt = WLAN_KEY_MGMT_PSK_SHA256;
			nxp_wlan_network.security.psk_len = params->psk_length;
			strncpy(nxp_wlan_network.security.psk, params->psk, params->psk_length);
		} else if (params->security == WIFI_SECURITY_TYPE_SAE) {
			nxp_wlan_network.security.type = WLAN_SECURITY_WPA3_SAE;
			nxp_wlan_network.security.password_len = params->sae_password_length;
			strncpy(nxp_wlan_network.security.password, params->sae_password,
				params->sae_password_length);
		} else if (params->security == WIFI_SECURITY_TYPE_SAE_H2E) {
			nxp_wlan_network.security.type = WLAN_SECURITY_WPA3_SAE;
			nxp_wlan_network.security.pwe_derivation = 1;
			nxp_wlan_network.security.password_len = params->sae_password_length;
			strncpy(nxp_wlan_network.security.password, params->sae_password,
				params->sae_password_length);
		} else if (params->security == WIFI_SECURITY_TYPE_SAE_AUTO) {
			nxp_wlan_network.security.type = WLAN_SECURITY_WPA3_SAE;
			nxp_wlan_network.security.pwe_derivation = 2;
			nxp_wlan_network.security.password_len = params->sae_password_length;
			strncpy(nxp_wlan_network.security.password, params->sae_password,
				params->sae_password_length);
		} else if (params->security == WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL) {
			nxp_wlan_network.security.type = WLAN_SECURITY_WPA2_WPA3_SAE_MIXED;
			nxp_wlan_network.security.psk_len = params->psk_length;
			strncpy(nxp_wlan_network.security.psk, params->psk, params->psk_length);
			nxp_wlan_network.security.password_len = params->psk_length;
			strncpy(nxp_wlan_network.security.password, params->psk,
				params->psk_length);
		} else {
			status = NXP_WIFI_RET_BAD_PARAM;
		}
	}

	if (status != NXP_WIFI_RET_SUCCESS) {
		LOG_ERR("Failed to connect to Wi-Fi access point");
		return -EAGAIN;
	}

	ret = wlan_add_network(&nxp_wlan_network);
	if (ret != WM_SUCCESS) {
		status = NXP_WIFI_RET_FAIL;
	}

	if (params->band != WIFI_FREQ_BAND_UNKNOWN) {
		ret = wlan_set_network_chanlist(nxp_wlan_network.name, NULL, 0, params->band);
		if (ret != WM_SUCCESS) {
			status = NXP_WIFI_RET_FAIL;
		}
	}

	ret = wlan_connect(nxp_wlan_network.name);
	if (ret != WM_SUCCESS) {
		status = NXP_WIFI_RET_FAIL;
	}

	return 0;
}

static int nxp_wifi_disconnect(const struct device *dev, struct net_if *iface)
{
	int status = NXP_WIFI_RET_SUCCESS;
	int ret;
	struct interface *if_handle = (struct interface *)dev->data;
	enum wlan_connection_state connection_state = WLAN_DISCONNECTED;

	if (s_nxp_wifi_State != NXP_WIFI_STARTED) {
		status = NXP_WIFI_RET_NOT_READY;
	}

	if (if_handle->state.interface != WLAN_BSS_TYPE_STA) {
		LOG_ERR("Wi-Fi not in station mode");
		return -EIO;
	}

	wlan_get_connection_state(&connection_state);
	if (connection_state == WLAN_DISCONNECTED) {
		s_nxp_wifi_StaConnected = false;
		wifi_mgmt_raise_disconnect_result_event(iface, -1);
		return NXP_WIFI_RET_SUCCESS;
	}

	if (status == NXP_WIFI_RET_SUCCESS) {
		ret = wlan_disconnect();
		if (ret != WM_SUCCESS) {
			status = NXP_WIFI_RET_FAIL;
		}
	}

	if (status != NXP_WIFI_RET_SUCCESS) {
		LOG_ERR("Failed to disconnect from AP");
		wifi_mgmt_raise_disconnect_result_event(iface, -1);
		return -EAGAIN;
	}

	wifi_mgmt_raise_disconnect_result_event(iface, 0);

	return 0;
}

#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT
static int nxp_wifi_uap_disconnect_sta(const struct device *dev __unused,
				       struct net_if *iface __unused,
				       const uint8_t *mac)
{
	int ret;

	if (!is_uap_started()) {
		LOG_ERR("Please start uap first!");
		return -EAGAIN;
	}

	ret = wlan_uap_disconnect_sta((uint8_t *)mac);
	if (ret != WM_SUCCESS) {
		LOG_ERR("Failed to disconnect STA");
	}

	return ret;
}
#endif

static inline enum wifi_security_type nxp_wifi_key_mgmt_to_zephyr(int key_mgmt, int pwe)
{
	switch (key_mgmt) {
	case WLAN_KEY_MGMT_NONE:
		return WIFI_SECURITY_TYPE_NONE;
	case WLAN_KEY_MGMT_OWE:
		return WIFI_SECURITY_TYPE_OWE;
	case WLAN_KEY_MGMT_PSK:
		return WIFI_SECURITY_TYPE_PSK;
	case WLAN_KEY_MGMT_PSK_SHA256:
		return WIFI_SECURITY_TYPE_PSK_SHA256;
	case WLAN_KEY_MGMT_PSK | WLAN_KEY_MGMT_PSK_SHA256:
		return WIFI_SECURITY_TYPE_PSK;
	case WLAN_KEY_MGMT_SAE:
		if (pwe == 1) {
			return WIFI_SECURITY_TYPE_SAE_H2E;
		} else if (pwe == 2) {
			return WIFI_SECURITY_TYPE_SAE_AUTO;
		} else {
			return WIFI_SECURITY_TYPE_SAE_HNP;
		}
		return WIFI_SECURITY_TYPE_SAE;
	case WLAN_KEY_MGMT_SAE | WLAN_KEY_MGMT_PSK:
		return WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL;
	default:
		return WIFI_SECURITY_TYPE_UNKNOWN;
	}
}

#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT
static int nxp_wifi_uap_status(const struct device *dev,
			       struct net_if *iface __unused,
			       struct wifi_iface_status *status)
{
	enum wlan_connection_state connection_state = WLAN_UAP_STOPPED;
	struct interface *if_handle = (struct interface *)&g_uap;

	wlan_get_uap_connection_state(&connection_state);

	switch (connection_state) {
	case WLAN_UAP_STARTED:
		status->state = WIFI_SAP_IFACE_ENABLED;
		break;
	case WLAN_UAP_STOPPED:
		status->state = WIFI_SAP_IFACE_DISABLED;
		break;
	default:
		status->state = WIFI_SAP_IFACE_DISABLED;
		break;
	}

	if (connection_state == WLAN_UAP_STARTED) {

		if (!wlan_get_current_uap_network(&nxp_wlan_uap_network)) {
			strncpy(status->ssid, nxp_wlan_uap_network.ssid, WIFI_SSID_MAX_LEN);
			status->ssid[WIFI_SSID_MAX_LEN - 1] = 0;
			status->ssid_len = strlen(status->ssid);

			memcpy(status->bssid, nxp_wlan_uap_network.bssid, WIFI_MAC_ADDR_LEN);

			status->rssi = nxp_wlan_uap_network.rssi;

			wlan_get_uap_channel(&status->channel);

			status->beacon_interval = nxp_wlan_uap_network.beacon_period;

			status->dtim_period = nxp_wlan_uap_network.dtim_period;

#ifdef CONFIG_NXP_WIFI_11AX_TWT
			status->twt_capable = true;
#endif

			if (if_handle->state.interface == WLAN_BSS_TYPE_STA) {
				status->iface_mode = WIFI_MODE_INFRA;
			} else if (if_handle->state.interface == WLAN_BSS_TYPE_UAP) {
				status->iface_mode = WIFI_MODE_AP;
			}

#ifdef CONFIG_NXP_WIFI_11AX
			if (nxp_wlan_uap_network.dot11ax) {
				status->link_mode = WIFI_6;
			}
#endif
#ifdef CONFIG_NXP_WIFI_11AC
			else if (nxp_wlan_uap_network.dot11ac) {
				status->link_mode = WIFI_5;
			}
#endif
			else if (nxp_wlan_uap_network.dot11n) {
				status->link_mode = WIFI_4;
			} else {
				status->link_mode = WIFI_3;
			}

			if (nxp_wlan_uap_network.channel != 0) {
				status->band =
					wifi_utils_chan_to_band(nxp_wlan_uap_network.channel);
			} else {
				/* ACS has not picked a channel yet, so report the
				 * band it was asked to scan. acs_band is 1 for
				 * 5 GHz and 0 for 2.4 GHz.
				 */
				status->band = nxp_wlan_uap_network.acs_band
						       ? WIFI_FREQ_BAND_5_GHZ
						       : WIFI_FREQ_BAND_2_4_GHZ;
			}

			status->security = nxp_wifi_key_mgmt_to_zephyr(
				nxp_wlan_uap_network.security.key_mgmt,
				nxp_wlan_uap_network.security.pwe_derivation);
			status->mfp =
				nxp_wlan_uap_network.security.mfpr
					? WIFI_MFP_REQUIRED
					: (nxp_wlan_uap_network.security.mfpc ? WIFI_MFP_OPTIONAL
									      : 0);
		}
	}

	return 0;
}
#endif

static int nxp_wifi_status(const struct device *dev,
			  struct net_if *iface __unused,
			  struct wifi_iface_status *status)
{
	enum wlan_connection_state connection_state = WLAN_DISCONNECTED;
	struct interface *if_handle = (struct interface *)dev->data;

	wlan_get_connection_state(&connection_state);

	if (s_nxp_wifi_State != NXP_WIFI_STARTED) {
		status->state = WIFI_STATE_INTERFACE_DISABLED;

		return 0;
	}

	if (connection_state == WLAN_DISCONNECTED) {
		status->state = WIFI_STATE_DISCONNECTED;
	} else if (connection_state == WLAN_SCANNING) {
		status->state = WIFI_STATE_SCANNING;
	} else if (connection_state == WLAN_ASSOCIATING) {
		status->state = WIFI_STATE_ASSOCIATING;
	} else if (connection_state == WLAN_ASSOCIATED) {
		status->state = WIFI_STATE_ASSOCIATED;
	} else if (connection_state == WLAN_AUTHENTICATED
			|| connection_state == WLAN_CONNECTED) {
		status->state = WIFI_STATE_COMPLETED;
		wlan_ds_rate ds_rate = {0};

		if (!wlan_get_current_network(&nxp_wlan_network)) {
			strncpy(status->ssid, nxp_wlan_network.ssid, WIFI_SSID_MAX_LEN - 1);
			status->ssid[WIFI_SSID_MAX_LEN - 1] = '\0';
			status->ssid_len = strlen(nxp_wlan_network.ssid);

			memcpy(status->bssid, nxp_wlan_network.bssid, WIFI_MAC_ADDR_LEN);

			status->rssi = nxp_wlan_network.rssi;

			status->channel = nxp_wlan_network.channel;

			status->beacon_interval = nxp_wlan_network.beacon_period;

			status->dtim_period = nxp_wlan_network.dtim_period;

			if (if_handle->state.interface == WLAN_BSS_TYPE_STA) {
				status->iface_mode = WIFI_MODE_INFRA;
			} else if (IS_ENABLED(CONFIG_NXP_WIFI_SOFTAP_SUPPORT) &&
				   (if_handle->state.interface == WLAN_BSS_TYPE_UAP)) {
				status->iface_mode = WIFI_MODE_AP;
			}

#ifdef CONFIG_NXP_WIFI_11AX
			if (nxp_wlan_network.dot11ax) {
				status->link_mode = WIFI_6;
			} else
#endif
#ifdef CONFIG_NXP_WIFI_11AC
				if (nxp_wlan_network.dot11ac) {
					status->link_mode = WIFI_5;
			} else
#endif
				if (nxp_wlan_network.dot11n) {
					status->link_mode = WIFI_4;
			} else {
				status->link_mode = WIFI_3;
			}
#ifdef CONFIG_NXP_WIFI_11AX_TWT
			status->twt_capable = nxp_wlan_network.twt_capab;
#else
			status->twt_capable = false;
#endif
			status->band = wifi_utils_chan_to_band(nxp_wlan_network.channel);
			status->security = nxp_wifi_key_mgmt_to_zephyr(
				nxp_wlan_network.security.key_mgmt,
				nxp_wlan_network.security.pwe_derivation);
			status->mfp = nxp_wlan_network.security.mfpr ? WIFI_MFP_REQUIRED :
				(nxp_wlan_network.security.mfpc ? WIFI_MFP_OPTIONAL : 0);
		}
		ds_rate.sub_command = WIFI_DS_GET_DATA_RATE;
		if (!wlan_get_data_rate(&ds_rate, WLAN_BSS_TYPE_STA)) {
			wifi_data_rate_t *datarate = (wifi_data_rate_t *)&ds_rate.param.data_rate;
			int lg_rate[12] = {1, 2, 5, 11, 6, 9, 12, 18, 24, 36, 48, 54};

			if (datarate->tx_rate_format == MLAN_RATE_FORMAT_LG &&
			    datarate->tx_data_rate < 12) {
				/* Legacy rates (in bps) */
				/* Need to feed Zephyr L2 Wi-Fi with rate value in unit of Mbps*/
				status->current_phy_tx_rate = lg_rate[datarate->tx_data_rate];
			} else if (datarate->tx_rate_format <= 3) {
				/* HT, VHT, HE rates (in bps) */
				/* Need to feed Zephyr L2 Wi-Fi with rate value in unit of Mbps*/
				status->current_phy_tx_rate = (datarate->tx_data_rate >> 1);
			}
		}
	}

	return 0;
}

#if defined(CONFIG_NET_STATISTICS_WIFI)
#ifdef CONFIG_NXP_WIFI_GET_LOG
static int nxp_wifi_get_detail_stats(int bss_type, wlan_pkt_stats_t *stats)
{
	int ret = -ENODEV;

	if (bss_type == WLAN_BSS_TYPE_STA) {
		ret = wlan_get_log(stats);
	} else if (IS_ENABLED(CONFIG_NXP_WIFI_SOFTAP_SUPPORT) &&
		   (bss_type == WLAN_BSS_TYPE_UAP)) {
		ret = wlan_uap_get_log(stats);
	}

	return ret;
}
#endif

static int nxp_wifi_stats(const struct device *dev,
			  struct net_if *iface,
			  struct net_stats_wifi *stats)
{
	struct interface *if_handle = (struct interface *)dev->data;
#ifdef CONFIG_NXP_WIFI_GET_LOG
	int ret;
	wlan_pkt_stats_t *wifi_stats;
#endif

	stats->bytes.received = if_handle->stats.bytes.received;
	stats->bytes.sent = if_handle->stats.bytes.sent;
	stats->pkts.rx = if_handle->stats.pkts.rx;
	stats->pkts.tx = if_handle->stats.pkts.tx;
	stats->errors.rx = if_handle->stats.errors.rx;
	stats->errors.tx = if_handle->stats.errors.tx;
	stats->broadcast.rx = if_handle->stats.broadcast.rx;
	stats->broadcast.tx = if_handle->stats.broadcast.tx;
	stats->multicast.rx = if_handle->stats.multicast.rx;
	stats->multicast.tx = if_handle->stats.multicast.tx;
	stats->unicast.rx = if_handle->stats.unicast.rx;
	stats->unicast.tx = if_handle->stats.unicast.tx;
	stats->overrun_count = if_handle->stats.errors.rx + if_handle->stats.errors.tx;

	if (!net_if_is_admin_up(iface)) {
		return 0;
	}

#ifdef CONFIG_NXP_WIFI_GET_LOG
	wifi_stats = k_malloc(sizeof(wlan_pkt_stats_t));
	if (!wifi_stats) {
		LOG_WRN("No mem for detailed statistics");
		return 0;
	}

	memset(wifi_stats, 0, sizeof(wlan_pkt_stats_t));
	ret = nxp_wifi_get_detail_stats(if_handle->state.interface, wifi_stats);
	if (ret != 0) {
		LOG_ERR("Get detailed statistics from Wi-Fi failed ret %d", ret);
		k_free(wifi_stats);
		return ret;
	}

	if (wifi_stats->bcn_rcv_cnt >= if_handle->stats.sta_mgmt.beacons_rx) {
		stats->sta_mgmt.beacons_rx = wifi_stats->bcn_rcv_cnt -
			if_handle->stats.sta_mgmt.beacons_rx;
	} else {
		/** we might have a new connection since last stats reset,
		 *  so stored stats is invalid
		 */
		stats->sta_mgmt.beacons_rx = wifi_stats->bcn_rcv_cnt;
	}

	if (wifi_stats->bcn_miss_cnt >= if_handle->stats.sta_mgmt.beacons_miss) {
		stats->sta_mgmt.beacons_miss = wifi_stats->bcn_miss_cnt -
			if_handle->stats.sta_mgmt.beacons_miss;
	} else {
		stats->sta_mgmt.beacons_miss = wifi_stats->bcn_miss_cnt;
	}

	k_free(wifi_stats);
#endif
	return 0;
}

int nxp_wifi_reset_stats(const struct device *dev, struct net_if *iface)
{
	struct interface *if_handle = (struct interface *)dev->data;
#ifdef CONFIG_NXP_WIFI_GET_LOG
	int ret;
	wlan_pkt_stats_t *wifi_stats;
#endif

	/* clear local statistics */
	memset(&if_handle->stats, 0, sizeof(if_handle->stats));

	if (!net_if_is_admin_up(iface)) {
		return 0;
	}

#ifdef CONFIG_NXP_WIFI_GET_LOG
	/* store firmware statistics */
	wifi_stats = k_malloc(sizeof(wlan_pkt_stats_t));
	if (!wifi_stats) {
		LOG_WRN("No mem to reset detailed statistics");
		return 0;
	}

	memset(wifi_stats, 0, sizeof(wlan_pkt_stats_t));
	ret = nxp_wifi_get_detail_stats(if_handle->state.interface, wifi_stats);
	if (ret != 0) {
		LOG_ERR("Reset detailed statistics from Wi-Fi failed ret %d", ret);
		k_free(wifi_stats);
		return ret;
	}

	if_handle->stats.sta_mgmt.beacons_rx =  wifi_stats->bcn_rcv_cnt;
	if_handle->stats.sta_mgmt.beacons_miss = wifi_stats->bcn_miss_cnt;

	k_free(wifi_stats);
#endif

	return 0;
}
#endif

#ifdef CONFIG_NXP_WIFI_STA_AUTO_CONN
static void nxp_wifi_auto_connect(void)
{
	int ssid_len = strlen(CONFIG_NXP_WIFI_STA_AUTO_SSID);
	int psk_len = strlen(CONFIG_NXP_WIFI_STA_AUTO_PASSWORD);
	struct wifi_connect_req_params params = {0};
	char ssid[IEEEtypes_SSID_SIZE] = {0};
	char psk[WLAN_PSK_MAX_LENGTH] = {0};

	if (ssid_len >= IEEEtypes_SSID_SIZE) {
		LOG_ERR("AutoConnect SSID too long");
		return;
	}
	if (ssid_len == 0) {
		LOG_ERR("AutoConnect SSID NULL");
		return;
	}

	strcpy(ssid, CONFIG_NXP_WIFI_STA_AUTO_SSID);

	if (psk_len == 0) {
		params.security = WIFI_SECURITY_TYPE_NONE;
	} else if (psk_len >= WLAN_PSK_MIN_LENGTH && psk_len < WLAN_PSK_MAX_LENGTH) {
		strcpy(psk, CONFIG_NXP_WIFI_STA_AUTO_PASSWORD);
		params.security = WIFI_SECURITY_TYPE_PSK;
	} else {
		LOG_ERR("AutoConnect invalid password length %d", psk_len);
		return;
	}

	params.channel = WIFI_CHANNEL_ANY;
	params.ssid = &ssid[0];
	params.ssid_length = ssid_len;
	params.psk = &psk[0];
	params.psk_length = psk_len;

	LOG_DBG("AutoConnect SSID[%s]", ssid);
	nxp_wifi_connect(net_if_get_device(g_mlan.netif), &params);
}
#endif

#ifdef CONFIG_NXP_WIFI_11K
static int nxp_wifi_11k_cfg(const struct device *dev,
			    struct net_if *iface __unused,
			    struct wifi_11k_params *params)
{
	if (params->oper == WIFI_MGMT_GET) {
		params->enable_11k = wlan_get_host_11k_status();
	} else {
		wlan_host_11k_cfg(params->enable_11k);
	}

	return 0;
}

static int nxp_wifi_11k_neighbor_request(const struct device *dev,
					 struct net_if *iface __unused,
					 struct wifi_11k_params *params)
{
	int ret = WM_SUCCESS;

	if (params != NULL) {
		if (strlen(params->ssid) > WIFI_SSID_MAX_LEN) {
			LOG_ERR("ssid too long");
			return -EINVAL;
		}

		ret = wlan_host_11k_neighbor_req(params->ssid);
		if (ret != WM_SUCCESS) {
			LOG_ERR("send neighbor report request fail");
			return -EAGAIN;
		}
	}

	return 0;
}
#endif

#ifdef CONFIG_NXP_WIFI_11V
static int nxp_wifi_btm_query(const struct device *dev,
			      struct net_if *iface __unused,
			      uint8_t reason)
{
	return wlan_host_11v_bss_trans_query(reason);
}
#endif

static int nxp_wifi_power_save(const struct device *dev,
			       struct net_if *iface __unused,
			       struct wifi_ps_params *params)
{
	int status = NXP_WIFI_RET_SUCCESS;
	int ret = WM_SUCCESS;
	uint32_t syncBit;
	struct interface *if_handle = (struct interface *)dev->data;

	if (if_handle->state.interface != WLAN_BSS_TYPE_STA) {
		LOG_ERR("Wi-Fi not in station mode");
		return -EIO;
	}

	if (s_nxp_wifi_State != NXP_WIFI_STARTED) {
		status = NXP_WIFI_RET_NOT_READY;
	}

	if (status == NXP_WIFI_RET_SUCCESS) {

		switch (params->type) {
		case WIFI_PS_PARAM_STATE:
			if (params->enabled == WIFI_PS_DISABLED) {
				k_event_clear(&s_nxp_wifi_SyncEvent, NXP_WIFI_SYNC_PS_GROUP);
				ret = wlan_deepsleepps_off();
				if (ret != WM_SUCCESS) {
					status = NXP_WIFI_RET_FAIL;
				}

				if (status == NXP_WIFI_RET_SUCCESS) {
					syncBit = k_event_wait(&s_nxp_wifi_SyncEvent,
							       NXP_WIFI_SYNC_PS_GROUP, false,
							       NXP_WIFI_SYNC_TIMEOUT_MS);
					k_event_clear(&s_nxp_wifi_SyncEvent,
						      NXP_WIFI_SYNC_PS_GROUP);
					if (syncBit & NXP_WIFI_EVENT_BIT(WLAN_REASON_PS_EXIT)) {
						status = NXP_WIFI_RET_SUCCESS;
					} else {
						status = NXP_WIFI_RET_TIMEOUT;
					}
				}

				if (status != NXP_WIFI_RET_SUCCESS) {
					LOG_DBG("Wi-Fi power save is already disabled");
					return -EAGAIN;
				}

				k_event_clear(&s_nxp_wifi_SyncEvent, NXP_WIFI_SYNC_PS_GROUP);
				ret = wlan_ieeeps_off();
				if (ret != WM_SUCCESS) {
					status = NXP_WIFI_RET_FAIL;
				}

				if (status == NXP_WIFI_RET_SUCCESS) {
					syncBit = k_event_wait(&s_nxp_wifi_SyncEvent,
							       NXP_WIFI_SYNC_PS_GROUP, false,
							       NXP_WIFI_SYNC_TIMEOUT_MS);
					k_event_clear(&s_nxp_wifi_SyncEvent,
						      NXP_WIFI_SYNC_PS_GROUP);
					if (syncBit & NXP_WIFI_EVENT_BIT(WLAN_REASON_PS_EXIT)) {
						status = NXP_WIFI_RET_SUCCESS;
					} else {
						status = NXP_WIFI_RET_TIMEOUT;
					}
				}

				if (status != NXP_WIFI_RET_SUCCESS) {
					LOG_DBG("Wi-Fi power save is already disabled");
					return -EAGAIN;
				}
			} else if (params->enabled == WIFI_PS_ENABLED) {
				k_event_clear(&s_nxp_wifi_SyncEvent, NXP_WIFI_SYNC_PS_GROUP);
				ret = wlan_deepsleepps_on();
				if (ret != WM_SUCCESS) {
					status = NXP_WIFI_RET_FAIL;
				}

				if (status == NXP_WIFI_RET_SUCCESS) {
					syncBit = k_event_wait(&s_nxp_wifi_SyncEvent,
							       NXP_WIFI_SYNC_PS_GROUP, false,
							       NXP_WIFI_SYNC_TIMEOUT_MS);
					k_event_clear(&s_nxp_wifi_SyncEvent,
						      NXP_WIFI_SYNC_PS_GROUP);
					if (syncBit & NXP_WIFI_EVENT_BIT(WLAN_REASON_PS_ENTER)) {
						status = NXP_WIFI_RET_SUCCESS;
					} else {
						status = NXP_WIFI_RET_TIMEOUT;
					}
				}

				if (status != NXP_WIFI_RET_SUCCESS) {
					LOG_DBG("Wi-Fi power save is already enabled");
					return -EAGAIN;
				}

				k_event_clear(&s_nxp_wifi_SyncEvent, NXP_WIFI_SYNC_PS_GROUP);
				ret = wlan_ieeeps_on((unsigned int)WAKE_ON_UNICAST |
						     (unsigned int)WAKE_ON_MAC_EVENT |
						     (unsigned int)WAKE_ON_MULTICAST |
						     (unsigned int)WAKE_ON_ARP_BROADCAST);

				if (ret != WM_SUCCESS) {
					status = NXP_WIFI_RET_FAIL;
				}

				if (status == NXP_WIFI_RET_SUCCESS) {
					syncBit = k_event_wait(&s_nxp_wifi_SyncEvent,
							       NXP_WIFI_SYNC_PS_GROUP, false,
							       NXP_WIFI_SYNC_TIMEOUT_MS);
					k_event_clear(&s_nxp_wifi_SyncEvent,
						      NXP_WIFI_SYNC_PS_GROUP);
					if (syncBit & NXP_WIFI_EVENT_BIT(WLAN_REASON_PS_ENTER)) {
						status = NXP_WIFI_RET_SUCCESS;
					} else {
						status = NXP_WIFI_RET_TIMEOUT;
					}
				}

				if (status != NXP_WIFI_RET_SUCCESS) {
					LOG_DBG("Wi-Fi power save is already enabled");
					return -EAGAIN;
				}
			}
			break;
		case WIFI_PS_PARAM_LISTEN_INTERVAL:
			wlan_configure_listen_interval((int)params->listen_interval);
			break;
		case WIFI_PS_PARAM_WAKEUP_MODE:
			if (params->wakeup_mode == WIFI_PS_WAKEUP_MODE_DTIM) {
				wlan_configure_listen_interval(0);
			}
			break;
#ifdef CONFIG_NXP_WIFI_WMM_UAPSD
		case WIFI_PS_PARAM_MODE:
			if (params->mode == WIFI_PS_MODE_WMM) {
				ret = wlan_set_wmm_uapsd(1);

				if (ret != WM_SUCCESS) {
					status = NXP_WIFI_RET_FAIL;
				}
			} else if (params->mode == WIFI_PS_MODE_LEGACY) {
				ret = wlan_set_wmm_uapsd(0);

				if (ret != WM_SUCCESS) {
					status = NXP_WIFI_RET_FAIL;
				}
			}
#endif
			break;
		case WIFI_PS_PARAM_TIMEOUT:
			wlan_configure_delay_to_ps((int)params->timeout_ms);
			break;
		default:
			status = NXP_WIFI_RET_FAIL;
			break;
		}
	}

	if (status != NXP_WIFI_RET_SUCCESS) {
		LOG_ERR("Failed to set Wi-Fi power save");
		return -EAGAIN;
	}

	return 0;
}

int nxp_wifi_get_power_save(const struct device *dev,
			    struct net_if *iface __unused,
			    struct wifi_ps_config *config)
{
	int status = NXP_WIFI_RET_SUCCESS;
	struct interface *if_handle = (struct interface *)dev->data;

	if (if_handle->state.interface != WLAN_BSS_TYPE_STA) {
		LOG_ERR("Wi-Fi not in station mode");
		return -EIO;
	}

	if (s_nxp_wifi_State != NXP_WIFI_STARTED) {
		status = NXP_WIFI_RET_NOT_READY;
	}

	if (status == NXP_WIFI_RET_SUCCESS) {
		if (config) {
			if (wlan_is_power_save_enabled()) {
				config->ps_params.enabled = WIFI_PS_ENABLED;
			} else {
				config->ps_params.enabled = WIFI_PS_DISABLED;
			}

			config->ps_params.listen_interval = wlan_get_listen_interval();

			config->ps_params.timeout_ms = wlan_get_delay_to_ps();
			if (config->ps_params.listen_interval) {
				config->ps_params.wakeup_mode = WIFI_PS_WAKEUP_MODE_LISTEN_INTERVAL;
			} else {
				config->ps_params.wakeup_mode = WIFI_PS_WAKEUP_MODE_DTIM;
			}

#ifdef CONFIG_NXP_WIFI_WMM_UAPSD
			if (wlan_is_wmm_uapsd_enabled()) {
				config->ps_params.mode = WIFI_PS_MODE_WMM;
			} else {
				config->ps_params.mode = WIFI_PS_MODE_LEGACY;
			}
#else
			config->ps_params.mode = WIFI_PS_MODE_LEGACY;
#endif
		} else {
			status = NXP_WIFI_RET_FAIL;
		}
	}

	if (status != NXP_WIFI_RET_SUCCESS) {
		LOG_ERR("Failed to get Wi-Fi power save config");
		return -EAGAIN;
	}

	return 0;
}

static int nxp_wifi_reg_domain(const struct device *dev, struct net_if *iface __unused,
			       struct wifi_reg_domain *reg_domain)
{
	int ret;
	uint8_t index = 0;
	chan_freq_power_t *nxp_wifi_chan_freq_power = NULL;
	int nxp_wifi_cfp_no = 0;

	if (reg_domain->oper == WIFI_MGMT_GET) {
		nxp_wifi_chan_freq_power = (chan_freq_power_t *)wlan_get_regulatory_domain(0,
				&nxp_wifi_cfp_no);
		if (nxp_wifi_chan_freq_power != NULL) {
			for (int i = 0; i < nxp_wifi_cfp_no; i++) {
				reg_domain->chan_info[i].center_frequency =
					nxp_wifi_chan_freq_power[i].freq;
				reg_domain->chan_info[i].max_power =
					nxp_wifi_chan_freq_power[i].max_tx_power;
				reg_domain->chan_info[i].supported = 1;
				reg_domain->chan_info[i].passive_only =
					nxp_wifi_chan_freq_power[i].passive_scan_or_radar_detect;
				reg_domain->chan_info[i].dfs =
					nxp_wifi_chan_freq_power[i].passive_scan_or_radar_detect;
			}
			index = nxp_wifi_cfp_no;
		}

		nxp_wifi_chan_freq_power = (chan_freq_power_t *)wlan_get_regulatory_domain(1,
				&nxp_wifi_cfp_no);
		if (nxp_wifi_chan_freq_power != NULL) {
			for (int i = 0; i < nxp_wifi_cfp_no; i++) {
				reg_domain->chan_info[index + i].center_frequency =
					nxp_wifi_chan_freq_power[i].freq;
				reg_domain->chan_info[index + i].max_power =
					nxp_wifi_chan_freq_power[i].max_tx_power;
				reg_domain->chan_info[index + i].supported = 1;
				reg_domain->chan_info[index + i].passive_only =
					nxp_wifi_chan_freq_power[i].passive_scan_or_radar_detect;
				reg_domain->chan_info[index + i].dfs =
					nxp_wifi_chan_freq_power[i].passive_scan_or_radar_detect;
			}
			index += nxp_wifi_cfp_no;
		}
		reg_domain->num_channels = index;
		wlan_get_country_code(reg_domain->country_code);
	} else {
		if (is_uap_started()) {
			LOG_ERR("region code can not be set after uAP start!");
			return -EAGAIN;
		}

		ret = wlan_set_country_code(reg_domain->country_code);
		if (ret != WM_SUCCESS) {
			LOG_ERR("Unable to set country code: %s", reg_domain->country_code);
			return -EAGAIN;
		}

		ret = wlan_create_dnld_countryinfo();
		if (ret != WM_SUCCESS) {
			LOG_ERR("Unable to create and download countryinfo");
			return -EAGAIN;
		}

	}
	return 0;
}

#ifdef CONFIG_NXP_WIFI_11AX_TWT
static int nxp_wifi_set_twt(const struct device *dev,
			    struct net_if *iface __unused,
			    struct wifi_twt_params *params)
{
	wlan_twt_setup_config_t twt_setup_conf;
	wlan_twt_teardown_config_t teardown_conf;
	int ret = -1;

	if (params->negotiation_type == WIFI_TWT_INDIVIDUAL) {
		params->negotiation_type = 0;
	} else if (params->negotiation_type == WIFI_TWT_BROADCAST) {
		params->negotiation_type = 3;
	}

	if (params->operation == WIFI_TWT_SETUP) {
		twt_setup_conf.implicit = params->setup.implicit;
		twt_setup_conf.announced = params->setup.announce;
		twt_setup_conf.trigger_enabled = params->setup.trigger;
		twt_setup_conf.twt_info_disabled = params->setup.twt_info_disable;
		twt_setup_conf.negotiation_type = params->negotiation_type;
		twt_setup_conf.twt_wakeup_duration = params->setup.twt_wake_interval;
		twt_setup_conf.flow_identifier = params->flow_id;
		twt_setup_conf.hard_constraint = 1;
		twt_setup_conf.twt_exponent = params->setup.twt_exponent;
		twt_setup_conf.twt_mantissa = params->setup.twt_mantissa;
		twt_setup_conf.twt_request = params->setup.responder;
		ret = wlan_set_twt_setup_cfg(&twt_setup_conf);
	} else if (params->operation == WIFI_TWT_TEARDOWN) {
		teardown_conf.flow_identifier = params->flow_id;
		teardown_conf.negotiation_type = params->negotiation_type;
		teardown_conf.teardown_all_twt = params->teardown.teardown_all;
		ret = wlan_set_twt_teardown_cfg(&teardown_conf);
	}

	return ret;
}

#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT
static int nxp_wifi_set_btwt(const struct device *dev,
			     struct net_if *iface __unused,
			     struct wifi_twt_params *params)
{
	wlan_btwt_config_t btwt_config;

	memset(&btwt_config, 0, sizeof(wlan_btwt_config_t));

	btwt_config.bcast_bet_sta_wait = params->btwt.btwt_sta_wait;
	btwt_config.bcast_offset = params->btwt.btwt_offset;
	btwt_config.bcast_twtli = params->btwt.btwt_li;
	btwt_config.count = params->btwt.btwt_count;

	for (int i = 0; i < btwt_config.count; i++) {
		btwt_config.btwt_sets[i].btwt_id
			= params->btwt.btwt_set_cfg[i].btwt_id;
		btwt_config.btwt_sets[i].bcast_mantissa
			= params->btwt.btwt_set_cfg[i].btwt_mantissa;
		btwt_config.btwt_sets[i].bcast_exponent
			= params->btwt.btwt_set_cfg[i].btwt_exponent;
		btwt_config.btwt_sets[i].nominal_wake
			= params->btwt.btwt_set_cfg[i].btwt_nominal_wake;
	}

	return wlan_set_btwt_cfg(&btwt_config);
}
#endif
#endif

static int nxp_wifi_set_rts_threshold(const struct device *dev,
				      struct net_if *iface __unused,
				      unsigned int rts_threshold)
{
	int ret = -1;

#if CONFIG_NXP_WIFI_RTS_THRESHOLD
	if (rts_threshold == -1) {
		rts_threshold = MLAN_RTS_MAX_VALUE;
	}

	ret = wlan_set_rts(rts_threshold);
#endif

	return ret;
}

#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT
static int nxp_wifi_ap_set_rts_threshold(const struct device *dev,
					 struct net_if *iface __unused,
					 unsigned int rts_threshold)
{
	int ret = -1;

#if CONFIG_NXP_WIFI_RTS_THRESHOLD
	if (rts_threshold == -1) {
		rts_threshold = MLAN_RTS_MAX_VALUE;
	}

	ret = wlan_set_uap_rts(rts_threshold);
#endif

	return ret;
}
#endif

static void nxp_wifi_sta_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct interface *intf = dev->data;

	net_eth_set_if_type_wifi(iface);
	intf->netif = iface;
#ifdef CONFIG_WIFI_NM
#ifndef CONFIG_WIFI_NM_WPA_SUPPLICANT
	wifi_nm_register_mgd_type_iface(wifi_nm_get_instance("wifi_sta"),
			WIFI_TYPE_STA, iface);
#endif
#endif
	g_mlan.state.interface = WLAN_BSS_TYPE_STA;

	nxp_wifi_start_if_all_ready();
}

#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT

static void nxp_wifi_uap_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct interface *intf = dev->data;

	net_eth_set_if_type_wifi(iface);
	intf->netif = iface;

#ifdef CONFIG_WIFI_NM
#ifndef CONFIG_WIFI_NM_HOSTAPD_AP
	wifi_nm_register_mgd_type_iface(wifi_nm_get_instance("wifi_sap"),
			WIFI_TYPE_SAP, iface);
#endif
#endif
	g_uap.state.interface = WLAN_BSS_TYPE_UAP;

	nxp_wifi_start_if_all_ready();
}

#endif

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
static void nxp_wifi_p2p_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct interface *intf = dev->data;

	net_eth_set_if_type_wifi(iface);
	intf->netif = iface;

	g_wfd.state.interface = WLAN_BSS_TYPE_WIFIDIRECT;

	nxp_wifi_start_if_all_ready();
}
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P */

static NXP_WIFI_SET_FUNC_ATTR int nxp_wifi_send(const struct device *dev, struct net_pkt *pkt)
{
#if defined(CONFIG_NET_STATISTICS_WIFI)
	struct interface *if_handle = (struct interface *)dev->data;
	const int pkt_len = net_pkt_get_len(pkt);
	struct net_eth_hdr *hdr = NET_ETH_HDR(pkt);
#endif

	/* Enqueue packet for transmission */
	if (nxp_wifi_internal_tx(dev, pkt, 0) != WM_SUCCESS) {
		goto out;
	}

#if defined(CONFIG_NET_STATISTICS_WIFI)
	if_handle->stats.bytes.sent += pkt_len;
	if_handle->stats.pkts.tx++;

	if (net_eth_is_addr_multicast(&hdr->dst)) {
		if_handle->stats.multicast.tx++;
	} else if (net_eth_is_addr_broadcast(&hdr->dst)) {
		if_handle->stats.broadcast.tx++;
	} else {
		if_handle->stats.unicast.tx++;
	}
#endif

	return 0;

out:
#if defined(CONFIG_NET_STATISTICS_WIFI)
	if_handle->stats.errors.tx++;
#endif
	return -EIO;
}

static NXP_WIFI_SET_FUNC_ATTR int nxp_wifi_recv(struct net_if *iface, struct net_pkt *pkt)
{
#if defined(CONFIG_NET_STATISTICS_WIFI)
	struct interface *if_handle = (struct interface *)(net_if_get_device(iface)->data);
	const int pkt_len = net_pkt_get_len(pkt);
	struct net_eth_hdr *hdr = NET_ETH_HDR(pkt);
#endif

	if (net_recv_data(iface, pkt) < 0) {
		goto out;
	}

#if defined(CONFIG_NET_STATISTICS_WIFI)
	if (net_eth_is_addr_broadcast(&hdr->dst)) {
		if_handle->stats.broadcast.rx++;
	} else if (net_eth_is_addr_multicast(&hdr->dst)) {
		if_handle->stats.multicast.rx++;
	} else {
		if_handle->stats.unicast.rx++;
	}

	if_handle->stats.bytes.received += pkt_len;
	if_handle->stats.pkts.rx++;
#endif

	return 0;

out:
#if defined(CONFIG_NET_STATISTICS_WIFI)
	if_handle->stats.errors.rx++;
#endif
	return -EIO;
}

#ifdef CONFIG_NXP_RW610
extern void WL_MCI_WAKEUP0_DriverIRQHandler(void);
extern void WL_MCI_WAKEUP_DONE0_DriverIRQHandler(void);
#endif

#ifdef CONFIG_PM_DEVICE
#ifndef CONFIG_NXP_RW610
struct gpio_callback wakeup_callback;

static void gpio_wakeup_callback(const struct device *port, struct gpio_callback *cb,
				 gpio_port_pins_t pins)
{
	/* TODO: Reserved for future use. */
}
#endif
#endif

static int nxp_wifi_dev_init(const struct device *dev)
{
	struct nxp_wifi_dev *nxp_wifi = &nxp_wifi0;

	k_mutex_init(&nxp_wifi->mutex);

	nxp_wifi_shell_register(nxp_wifi);

#ifdef CONFIG_NXP_RW610
	IRQ_CONNECT(IMU_IRQ_N, IMU_IRQ_P, WL_MCI_WAKEUP0_DriverIRQHandler, 0, 0);
	IRQ_CONNECT(IMU_WAKEUP_IRQ_N, IMU_WAKEUP_IRQ_P, WL_MCI_WAKEUP_DONE0_DriverIRQHandler, 0, 0);
#if (DT_INST_PROP(0, wakeup_source))
#if DT_INST_NODE_HAS_PROP(0, wakeup_ctrls)
	const struct wuc_dt_spec wakeup = WUC_DT_SPEC_INST_GET(0);
	int ret = wuc_enable_wakeup_source_dt(&wakeup);

	if (ret != 0) {
		return ret;
	}
#else
	NXP_ENABLE_WAKEUP_SIGNAL(IMU_IRQ_N);
#endif
#endif /* DT_INST_PROP */
#else
#ifdef CONFIG_PM_DEVICE
#if DT_NODE_HAS_PROP(DT_DRV_INST(0), wakeup_gpios)
	int err = 0;
	struct gpio_dt_spec wakeup = GPIO_DT_SPEC_GET(DT_DRV_INST(0), wakeup_gpios);

	if (!gpio_is_ready_dt(&wakeup)) {
		LOG_ERR("Error: failed to configure wakeup %s pin %d", wakeup.port->name,
			wakeup.pin);
		return -EIO;
	}

	/* Configure wakeup gpio as input  */
	err = gpio_pin_configure_dt(&wakeup, GPIO_INPUT);
	if (err) {
		LOG_ERR("Error %d: failed to configure wakeup %s pin %d", err,
			wakeup.port->name, wakeup.pin);
		return err;
	}

	err = gpio_pin_set_dt(&wakeup, 0);
	if (err) {
		return err;
	}

	/* Configure wakeup gpio interrupt */
	err = gpio_pin_interrupt_configure_dt(&wakeup, GPIO_INT_EDGE_FALLING);
	if (err) {
		return err;
	}

	/* Set wakeup gpio callback function */
	gpio_init_callback(&wakeup_callback, gpio_wakeup_callback, BIT(wakeup.pin));
	err = gpio_add_callback_dt(&wakeup, &wakeup_callback);
	if (err) {
		return err;
	}
#endif
#endif
#endif
	return 0;
}

static int nxp_wifi_set_config(const struct device *dev,
			       struct net_if *iface __unused,
			       enum ethernet_config_type type,
			       const struct ethernet_config *config)
{
	struct interface *if_handle = (struct interface *)dev->data;

	switch (type) {
	case ETHERNET_CONFIG_TYPE_MAC_ADDRESS:
		memcpy(if_handle->mac_address, config->mac_address.addr, 6);

		if (if_handle->state.interface == WLAN_BSS_TYPE_STA) {
			if (wlan_set_sta_mac_addr(if_handle->mac_address)) {
				LOG_ERR("Failed to set Wi-Fi MAC Address");
				return -ENOEXEC;
			}
		} else if (IS_ENABLED(CONFIG_NXP_WIFI_SOFTAP_SUPPORT) &&
			   (if_handle->state.interface == WLAN_BSS_TYPE_UAP)) {
			if (wlan_set_uap_mac_addr(if_handle->mac_address)) {
				LOG_ERR("Failed to set Wi-Fi MAC Address");
				return -ENOEXEC;
			}
		} else {
			LOG_ERR("Invalid Interface index");
			return -ENOEXEC;
		}
		break;
	case ETHERNET_CONFIG_TYPE_PROMISC_MODE:
		/* nothing to do */
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static int nxp_wifi_get_config(const struct device *dev,
			       struct net_if *iface __unused,
			       enum ethernet_config_type type,
			       struct ethernet_config *config)
{
	switch (type) {
	case ETHERNET_CONFIG_TYPE_EXTRA_TX_PKT_HEADROOM:
		config->extra_tx_pkt_headroom = CONFIG_NXP_WIFI_EXTRA_TX_HEADROOM;
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static enum ethernet_hw_caps nxp_wifi_get_capa(const struct device *dev,
					       struct net_if *iface __unused)
{
	return ETHERNET_PROMISC_MODE;
}

#ifdef CONFIG_PM_DEVICE
#ifdef CONFIG_NXP_RW610
void device_pm_dump_wakeup_source(void)
{
#ifdef CONFIG_WIFI_LOG_LEVEL_DBG
	if (POWER_GetWakeupStatus(IMU_IRQ_N)) {
		LOG_DBG("Wakeup by WLAN");
		POWER_ClearWakeupStatus(IMU_IRQ_N);
	} else if (POWER_GetWakeupStatus(41)) {
		LOG_DBG("Wakeup by OSTIMER");
		POWER_ClearWakeupStatus(41);
	} else if (POWER_GetWakeupStatus(32)) {
		LOG_DBG("Wakeup by RTC");
		POWER_ClearWakeupStatus(32);
	}
#endif
}
#endif

#ifdef CONFIG_NXP_WIFI_HOST_SLEEP
static bool nxp_wifi_wlan_wakeup(void)
{
#ifdef CONFIG_NXP_RW610
	return POWER_GetWakeupStatus(WL_MCI_WAKEUP0_IRQn);
#elif CONFIG_NXP_IW610 || CONFIG_NXP_IW61X
	return GPC_GetIRQStatusFlag(GPC, GPIO1_Combined_0_15_IRQn);
#elif CONFIG_NXP_IW416
	return GPC_GetIRQStatusFlag(GPC, GPIO1_Combined_16_31_IRQn);
#elif defined(CONFIG_SOC_SERIES_IMX9)
	/* imx91 has no GPC, read WL_WAKE_HOST GPIO directly instead */
#if DT_NODE_HAS_PROP(DT_DRV_INST(0), wakeup_gpios)
	struct gpio_dt_spec wakeup = GPIO_DT_SPEC_GET(DT_DRV_INST(0), wakeup_gpios);

	return gpio_pin_get_dt(&wakeup) == 1;
#else
	return false;
#endif
#else
	return false;
#endif
}

static int device_wlan_pm_action(const struct device *dev, enum pm_device_action pm_action)
{
	int ret = 0;

	switch (pm_action) {
	case PM_DEVICE_ACTION_SUSPEND:
		if (wlan_is_stopped() && wlan_host_sleep_state && !wakelock_isheld()) {
			return ret;
		}

		if (!wlan_host_sleep_state || !wlan_is_started() || wakelock_isheld()
#ifdef CONFIG_NXP_WIFI_WMM_UAPSD
		    || wlan_is_wmm_uapsd_enabled()
#endif
		) {
			return -EBUSY;
		}
		/*
		 * Trigger host sleep handshake here. Before handshake is done, host is not allowed
		 * to enter low power mode
		 */
		if (!is_hs_handshake_done) {
			is_hs_handshake_done = WLAN_HOSTSLEEP_IN_PROCESS;
			ret = wlan_hs_send_event(HOST_SLEEP_HANDSHAKE, NULL);
			if (ret != 0) {
				return -EFAULT;
			}
			return -EBUSY;
		}
		if (is_hs_handshake_done == WLAN_HOSTSLEEP_IN_PROCESS) {
			return -EBUSY;
		}
		if (is_hs_handshake_done == WLAN_HOSTSLEEP_FAIL) {
			is_hs_handshake_done = 0;
			return -EFAULT;
		}
		break;
	case PM_DEVICE_ACTION_RESUME:
		if (wlan_is_stopped() != 0 && wlan_host_sleep_state != 0) {
			ret = wlan_hs_send_event(HOST_SLEEP_HANDSHAKE_SKIP, NULL);
			if (ret != 0) {
				return -EFAULT;
			}

			if (wlan_host_sleep_state == HOST_SLEEP_ONESHOT) {
				wlan_host_sleep_state = HOST_SLEEP_DISABLE;
			}
			return ret;
		}
		/*
		 * Cancel host sleep in firmware and dump wakekup source.
		 * If sleep state is periodic, start timer to keep host in full power state for 5s.
		 * User can use this time to issue other commands.
		 */
		if (is_hs_handshake_done == WLAN_HOSTSLEEP_SUCCESS) {
			/* If we are not woken up by WLAN, skip posting host sleep exit event.
			 * And skip host sleep handshake next time we are about to sleep.
			 */
			if (nxp_wifi_wlan_wakeup()) {
				ret = wlan_hs_send_event(HOST_SLEEP_EXIT, NULL);
				if (ret != 0) {
					return -EFAULT;
				}
				wlan_hs_handshake_cfg(false);
			} else {
				LOG_DBG("Wakeup by other sources");
				wlan_hs_handshake_cfg(true);
			}
#ifdef CONFIG_NXP_RW610
			device_pm_dump_wakeup_source();
#endif
			if (wlan_host_sleep_state == HOST_SLEEP_ONESHOT) {
				wlan_host_sleep_state = HOST_SLEEP_DISABLE;
				wlan_hs_handshake_cfg(false);
			}
#ifndef CONFIG_BT
			if (skip_hs_handshake == true &&
			    is_hs_handshake_done == WLAN_HOSTSLEEP_SUCCESS) {
				ret = wlan_hs_send_event(HOST_SLEEP_HANDSHAKE_SKIP, NULL);
				if (ret != 0) {
					return -EFAULT;
				}
			}
#endif
		}
		break;
	default:
		break;
	}
	return ret;
}
#else
static int device_wlan_pm_action(const struct device *dev, enum pm_device_action pm_action)
{
	/* Host sleep not enabled, no PM actions needed */
	return 0;
}
#endif

PM_DEVICE_DT_INST_DEFINE(0, device_wlan_pm_action);
#endif

static uint32_t nxp_wifi_get_iface_caps(const struct device *dev,
					    struct net_if *iface)
{
#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT
	if (iface == (struct net_if *)net_get_uap_interface()) {
		/* uap interface: second net_if on this device */
		return BIT(WIFI_TYPE_SAP);
	}
#endif

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
	if (iface == (struct net_if *)net_get_wfd_interface()) {
		return BIT(WIFI_TYPE_P2P);
	}
#endif

	/* mlan interface: default STA */
	return BIT(WIFI_TYPE_STA);
}

static const struct wifi_mgmt_ops nxp_wifi_sta_mgmt = {
	.get_version = nxp_wifi_version,
	.scan = nxp_wifi_scan,
	.connect = nxp_wifi_connect,
	.disconnect = nxp_wifi_disconnect,
	.reg_domain = nxp_wifi_reg_domain,
#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT
	.ap_enable = nxp_wifi_start_ap,
	.ap_disable = nxp_wifi_stop_ap,
#endif
	.iface_status = nxp_wifi_status,
#if defined(CONFIG_NET_STATISTICS_WIFI)
	.get_stats = nxp_wifi_stats,
	.reset_stats = nxp_wifi_reset_stats,
#endif
#ifdef CONFIG_NXP_WIFI_11K
	.cfg_11k = nxp_wifi_11k_cfg,
	.send_11k_neighbor_request = nxp_wifi_11k_neighbor_request,
#endif
#ifdef CONFIG_NXP_WIFI_11V
	.btm_query = nxp_wifi_btm_query,
#endif
	.set_power_save = nxp_wifi_power_save,
	.get_power_save_config = nxp_wifi_get_power_save,
#ifdef CONFIG_NXP_WIFI_11AX_TWT
	.set_twt = nxp_wifi_set_twt,
#endif
	.set_rts_threshold = nxp_wifi_set_rts_threshold,
	.get_iface_caps = nxp_wifi_get_iface_caps,
};

#if defined(CONFIG_WIFI_NM) && !defined(CONFIG_WIFI_NM_WPA_SUPPLICANT)
DEFINE_WIFI_NM_INSTANCE(wifi_sta, &nxp_wifi_sta_mgmt);
#endif

#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT)
static const struct zep_wpa_supp_dev_ops nxp_wifi_drv_ops = {
	.init = wifi_nxp_wpa_supp_dev_init,
	.deinit                   = wifi_nxp_wpa_supp_dev_deinit,
	.scan2                    = wifi_nxp_wpa_supp_scan2,
	.scan_abort               = wifi_nxp_wpa_supp_scan_abort,
	.get_scan_results2        = wifi_nxp_wpa_supp_scan_results_get,
	.deauthenticate           = wifi_nxp_wpa_supp_deauthenticate,
	.authenticate             = wifi_nxp_wpa_supp_authenticate,
	.associate                = wifi_nxp_wpa_supp_associate,
	.set_key                  = wifi_nxp_wpa_supp_set_key,
	.set_supp_port            = wifi_nxp_wpa_supp_set_supp_port,
	.signal_poll              = wifi_nxp_wpa_supp_signal_poll,
	.send_mlme                = wifi_nxp_wpa_supp_send_mlme,
	.get_wiphy                = wifi_nxp_wpa_supp_get_wiphy,
	.get_capa                 = wifi_nxp_wpa_supp_get_capa,
	.get_conn_info            = wifi_nxp_wpa_supp_get_conn_info,
	.set_country              = wifi_nxp_wpa_supp_set_country,
	.get_country              = wifi_nxp_wpa_supp_get_country,
#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT
#ifdef CONFIG_WIFI_NM_HOSTAPD_AP
	.hapd_init                = wifi_nxp_hostapd_dev_init,
	.hapd_deinit              = wifi_nxp_hostapd_dev_deinit,
#endif
	.init_ap                  = wifi_nxp_wpa_supp_init_ap,
	.set_ap                   = wifi_nxp_hostapd_set_ap,
	.stop_ap                  = wifi_nxp_hostapd_stop_ap,
	.sta_remove               = wifi_nxp_hostapd_sta_remove,
	.sta_add                  = wifi_nxp_hostapd_sta_add,
	.do_acs                   = wifi_nxp_hostapd_do_acs,
	.get_inact_sec            = wifi_nxp_wpa_supp_sta_get_inact_sec,
#endif
	.dpp_listen               = wifi_nxp_wpa_dpp_listen,
	.remain_on_channel        = wifi_nxp_wpa_supp_remain_on_channel,
	.cancel_remain_on_channel = wifi_nxp_wpa_supp_cancel_remain_on_channel,
	.send_action_cancel_wait  = wifi_nxp_wpa_supp_cancel_action_wait,
	.sched_scan               = wifi_nxp_wpa_supp_sched_scan,
	.stop_sched_scan          = wifi_nxp_wpa_supp_stop_sched_scan,
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
	.register_frame           = wifi_nxp_wpa_supp_register_frame,
	.deinit_ap                = wifi_nxp_wpa_supp_deinit_ap,
	.set_p2p_powersave        = wifi_nxp_wpa_supp_set_p2p_powersave,
#endif
};
#endif

static DEVICE_API(wifi_native, nxp_wifi_sta_apis) = {
	.wifi_iface.iface_api.init = nxp_wifi_sta_init,
	.wifi_iface.set_config = nxp_wifi_set_config,
	.wifi_iface.get_config = nxp_wifi_get_config,
	.wifi_iface.send = nxp_wifi_send,
	.wifi_iface.get_capabilities = nxp_wifi_get_capa,
	.wifi_mgmt_api = &nxp_wifi_sta_mgmt,
#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT)
	.wifi_drv_ops = &nxp_wifi_drv_ops,
#endif
};

NET_DEVICE_INIT_INSTANCE(wifi_nxp_sta, "ml", 0, nxp_wifi_dev_init, PM_DEVICE_DT_INST_GET(0),
			 &g_mlan,
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
			 &wpa_supp_ops,
#else
			 NULL,
#endif
			 CONFIG_WIFI_INIT_PRIORITY, &nxp_wifi_sta_apis, ETHERNET_L2,
			 NET_L2_GET_CTX_TYPE(ETHERNET_L2), NET_ETH_MTU);

#ifdef CONFIG_NXP_WIFI_SOFTAP_SUPPORT
static const struct wifi_mgmt_ops nxp_wifi_uap_mgmt = {
	.ap_enable = nxp_wifi_start_ap,
	.ap_disable = nxp_wifi_stop_ap,
	.iface_status = nxp_wifi_uap_status,
#if defined(CONFIG_NET_STATISTICS_WIFI)
	.get_stats = nxp_wifi_stats,
	.reset_stats = nxp_wifi_reset_stats,
#endif
	.set_power_save = nxp_wifi_power_save,
	.get_power_save_config = nxp_wifi_get_power_save,
	.ap_config_params = nxp_wifi_ap_config_params,
#ifdef CONFIG_NXP_WIFI_11AX_TWT
	.set_btwt = nxp_wifi_set_btwt,
#endif
	.ap_sta_disconnect = nxp_wifi_uap_disconnect_sta,
	.set_rts_threshold = nxp_wifi_ap_set_rts_threshold,
	.get_iface_caps = nxp_wifi_get_iface_caps,
};

#if defined(CONFIG_WIFI_NM) && !defined(CONFIG_WIFI_NM_HOSTAPD_AP)
DEFINE_WIFI_NM_INSTANCE(wifi_sap, &nxp_wifi_uap_mgmt);
#endif

static DEVICE_API(wifi_native, nxp_wifi_uap_apis) = {
	.wifi_iface.iface_api.init = nxp_wifi_uap_init,
	.wifi_iface.set_config = nxp_wifi_set_config,
	.wifi_iface.get_config = nxp_wifi_get_config,
	.wifi_iface.send = nxp_wifi_send,
	.wifi_iface.get_capabilities = nxp_wifi_get_capa,
	.wifi_mgmt_api = &nxp_wifi_uap_mgmt,
#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT)
	.wifi_drv_ops = &nxp_wifi_drv_ops,
#endif
};

NET_DEVICE_INIT_INSTANCE(wifi_nxp_uap, "ua", 1, NULL, NULL, &g_uap,
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
			 &wpa_supp_ops,
#else
			 NULL,
#endif
			 CONFIG_WIFI_INIT_PRIORITY, &nxp_wifi_uap_apis, ETHERNET_L2,
			 NET_L2_GET_CTX_TYPE(ETHERNET_L2), NET_ETH_MTU);
#endif

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
static const struct wifi_mgmt_ops nxp_wifi_p2p_mgmt = {
	.iface_status = nxp_wifi_status,
#if defined(CONFIG_NET_STATISTICS_WIFI)
	.get_stats    = nxp_wifi_stats,
	.reset_stats  = nxp_wifi_reset_stats,
#endif
	.get_iface_caps = nxp_wifi_get_iface_caps,
};

static DEVICE_API(wifi_native,  nxp_wifi_p2p_apis) = {
	.wifi_iface.iface_api.init   = nxp_wifi_p2p_init,
	.wifi_iface.set_config       = nxp_wifi_set_config,
	.wifi_iface.get_config       = nxp_wifi_get_config,
	.wifi_iface.send             = nxp_wifi_send,
	.wifi_iface.get_capabilities = nxp_wifi_get_capa,
	.wifi_mgmt_api               = &nxp_wifi_p2p_mgmt,
#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT)
	.wifi_drv_ops                = &nxp_wifi_drv_ops,
#endif
};

NET_DEVICE_INIT_INSTANCE(wifi_nxp_wfd, "wf", 2, NULL, NULL, &g_wfd,
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
			 &wpa_supp_ops,
#else
			 NULL,
#endif
			 CONFIG_WIFI_INIT_PRIORITY, &nxp_wifi_p2p_apis,
			 ETHERNET_L2, NET_L2_GET_CTX_TYPE(ETHERNET_L2),
			 NET_ETH_MTU);
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P */

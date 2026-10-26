/*
 * Copyright (c) 2023 Cypress Semiconductor Corporation (an Infineon company) or
 * an affiliate of Cypress Semiconductor Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @brief AIROC Wi-Fi driver.
 */

#include <zephyr/logging/log.h>
#include <zephyr/net/conn_mgr/connectivity_wifi_mgmt.h>
#include <zephyr/net/wifi_utils.h>
#include <zephyr/sys/byteorder.h>
#include <airoc_wifi.h>
#include <airoc_whd_hal_common.h>
#include <whd_wlioctl.h>

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
#include <common/ieee802_11_common.h>
#endif

LOG_MODULE_REGISTER(infineon_airoc_wifi, CONFIG_WIFI_LOG_LEVEL);

#ifndef AIROC_WIFI_TX_PACKET_POOL_COUNT
#define AIROC_WIFI_TX_PACKET_POOL_COUNT (10)
#endif

#ifndef AIROC_WIFI_RX_PACKET_POOL_COUNT
#define AIROC_WIFI_RX_PACKET_POOL_COUNT (10)
#endif

#ifndef AIROC_WIFI_PACKET_POOL_SIZE
#define AIROC_WIFI_PACKET_POOL_SIZE (2400)
#endif

#ifndef AIROC_WIFI_ASSOC_INFO_MAX_SIZE
#define AIROC_WIFI_ASSOC_INFO_MAX_SIZE (512)
#endif

#ifndef AIROC_WIFI_TX_BIT_RATE_CONVERTER
#define AIROC_WIFI_TX_BIT_RATE_CONVERTER (500)
#endif

#ifndef AIROC_WIFI_MGMT_TX_MAX_SIZE
#define AIROC_WIFI_MGMT_TX_MAX_SIZE (256)
#endif

#define AIROC_WIFI_PACKET_POOL_COUNT                                                               \
	(AIROC_WIFI_TX_PACKET_POOL_COUNT + AIROC_WIFI_RX_PACKET_POOL_COUNT)

#define AIROC_WIFI_WAIT_SEMA_MS    (30 * 1000)
#define AIROC_WIFI_SCAN_TIMEOUT_MS (12 * 1000)
#define AIROC_WIFI_SCAN_ABORT_TIMEOUT_MS 2000

/* AIROC private functions */
static whd_result_t airoc_wifi_host_buffer_get(whd_buffer_t *buffer, whd_buffer_dir_t direction,
					       uint16_t size, uint32_t timeout_ms);
static void airoc_wifi_buffer_release(whd_buffer_t buffer, whd_buffer_dir_t direction);
static uint8_t *airoc_wifi_buffer_get_current_piece_data_pointer(whd_buffer_t buffer);
static uint16_t airoc_wifi_buffer_get_current_piece_size(whd_buffer_t buffer);
static whd_result_t airoc_wifi_buffer_set_size(whd_buffer_t buffer, unsigned short size);
static whd_result_t airoc_wifi_buffer_add_remove_at_front(whd_buffer_t *buffer,
							  int32_t add_remove_amount);
static void airoc_wifi_network_process_ethernet_data(whd_interface_t interface,
						     whd_buffer_t buffer);
int airoc_wifi_init_primary(const struct device *dev, whd_interface_t *interface,
			    whd_netif_funcs_t *netif_funcs, whd_buffer_funcs_t *buffer_if);

/* Allocate network pool */
NET_BUF_POOL_FIXED_DEFINE(airoc_pool, AIROC_WIFI_PACKET_POOL_COUNT, AIROC_WIFI_PACKET_POOL_SIZE, 0,
			  NULL);

/* AIROC globals */
static uint16_t ap_event_handler_index = 0xFF;

/* Use global iface pointer to support any Ethernet driver */
/* necessary for wifi callback functions */
static struct net_if *airoc_wifi_iface;

static whd_interface_t airoc_if;
static whd_interface_t airoc_sta_if;
static whd_interface_t airoc_ap_if;

static const whd_event_num_t sta_link_events[] = {WLC_E_LINK,
						  WLC_E_ASSOC,
						  WLC_E_SET_SSID,
						  WLC_E_JOIN,
						  WLC_E_EAPOL_MSG,
						  WLC_E_ESCAN_RESULT,
						  WLC_E_SCAN_COMPLETE,
						  WLC_E_DEAUTH_IND,
						  WLC_E_DISASSOC_IND,
						  WLC_E_PSK_SUP,
						  WLC_E_CSA_COMPLETE_IND,
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
						  WLC_E_EXT_AUTH_REQ,
						  WLC_E_EXT_AUTH_FRAME_RX,
#endif
						  WLC_E_NONE};

static const whd_event_num_t ap_link_events[] = {WLC_E_DISASSOC_IND, WLC_E_DEAUTH_IND,
						 WLC_E_ASSOC_IND,    WLC_E_REASSOC_IND,
						 WLC_E_AUTHORIZED,   WLC_E_NONE};

static uint16_t sta_event_handler_index = 0xFF;
static void airoc_event_task(void);
static struct airoc_wifi_data airoc_wifi_data = {0};

#if defined(SPI_DATA_IRQ_SHARED)
PINCTRL_DT_INST_DEFINE(0);
#endif

static struct airoc_wifi_config airoc_wifi_config = {
#if defined(CONFIG_AIROC_WIFI_BUS_SDIO)
	.bus_dev.bus_sdio = DEVICE_DT_GET(DT_INST_PARENT(0)),
#elif defined(CONFIG_AIROC_WIFI_BUS_SPI)
	.bus_dev.bus_spi = SPI_DT_SPEC_GET(DT_DRV_INST(0), AIROC_WIFI_SPI_OPERATION),
	.bus_select_gpio = GPIO_DT_SPEC_GET_OR(DT_DRV_INST(0), bus_select_gpios, {0}),
#if defined(SPI_DATA_IRQ_SHARED)
	.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(0),
#endif
#endif
	.wifi_reg_on_gpio = GPIO_DT_SPEC_GET_OR(DT_DRV_INST(0), wifi_reg_on_gpios, {0}),
	.wifi_host_wake_gpio = GPIO_DT_SPEC_GET_OR(DT_DRV_INST(0), wifi_host_wake_gpios, {0}),
	.wifi_dev_wake_gpio = GPIO_DT_SPEC_GET_OR(DT_DRV_INST(0), wifi_dev_wake_gpios, {0}),
};

static whd_buffer_funcs_t airoc_wifi_buffer_if_default = {
	.whd_host_buffer_get = airoc_wifi_host_buffer_get,
	.whd_buffer_release = airoc_wifi_buffer_release,
	.whd_buffer_get_current_piece_data_pointer =
		airoc_wifi_buffer_get_current_piece_data_pointer,
	.whd_buffer_get_current_piece_size = airoc_wifi_buffer_get_current_piece_size,
	.whd_buffer_set_size = airoc_wifi_buffer_set_size,
	.whd_buffer_add_remove_at_front = airoc_wifi_buffer_add_remove_at_front,
};

static whd_netif_funcs_t airoc_wifi_netif_if_default = {
	.whd_network_process_ethernet_data = airoc_wifi_network_process_ethernet_data,
};

struct airoc_wifi_event_t {
	uint8_t is_ap_event;
	whd_event_data_t *whd_event_data;
};

K_MSGQ_DEFINE_STATIC_TYPE(airoc_wifi_msgq, struct airoc_wifi_event_t, 10);
K_KERNEL_STACK_DEFINE(airoc_wifi_event_stack, CONFIG_AIROC_WIFI_EVENT_TASK_STACK_SIZE);
K_MUTEX_DEFINE(airoc_scan_lock);
static struct k_thread airoc_wifi_event_thread;

/*
 * AIROC Wi-Fi helper functions
 */
whd_interface_t airoc_wifi_get_whd_interface(void)
{
	return airoc_if;
}

static void airoc_wifi_scan_cb_search(whd_scan_result_t **result_ptr, void *user_data,
				      whd_scan_status_t status)
{
	struct airoc_wifi_data *data = user_data;
	const whd_ssid_t *ssid = &data->scan_search_ssid;

	k_mutex_lock(&airoc_scan_lock, K_FOREVER);
	if (!data->scan_search_pending) {
		k_mutex_unlock(&airoc_scan_lock);
		return;
	}
	if (status == WHD_SCAN_ABORTED || status == WHD_SCAN_COMPLETED_SUCCESSFULLY) {
		data->scan_abort_deadline = 0;
		data->scan_search_pending = false;
		k_sem_give(&data->sema_scan);
	} else if (status == WHD_SCAN_INCOMPLETE && result_ptr != NULL && *result_ptr != NULL &&
		   (*result_ptr)->SSID.length == ssid->length &&
		   memcmp((*result_ptr)->SSID.value, ssid->value, ssid->length) == 0) {
		data->scan_search_security = (*result_ptr)->security;
	}
	k_mutex_unlock(&airoc_scan_lock);
}

/* The caller holds airoc_scan_lock. */
static bool airoc_scan_busy(const struct airoc_wifi_data *data)
{
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
	if (data->supp_scan_state != AIROC_SUPP_SCAN_IDLE) {
		return true;
	}
#endif
	return data->scan_native_pending || data->scan_search_pending;
}

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
static void airoc_supp_scan_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(airoc_supp_scan_work, airoc_supp_scan_work_handler);
#endif

static void airoc_scan_abort_timeout_handler(struct k_work *work)
{
	struct airoc_wifi_data *data = &airoc_wifi_data;
	int64_t remaining;

	k_mutex_lock(&airoc_scan_lock, K_FOREVER);
	if (data->scan_abort_deadline == 0) {
		k_mutex_unlock(&airoc_scan_lock);
		return;
	}

	remaining = data->scan_abort_deadline - k_uptime_get();
	if (remaining > 0) {
		k_work_reschedule(k_work_delayable_from_work(work), K_MSEC(remaining));
		k_mutex_unlock(&airoc_scan_lock);
		return;
	}

	LOG_WRN("Timed out waiting for scan abort");
	data->scan_abort_deadline = 0;
	data->scan_native_pending = false;
	data->scan_search_pending = false;
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
	if (data->supp_scan_state == AIROC_SUPP_SCAN_ABORTING) {
		data->supp_scan_state = AIROC_SUPP_SCAN_ABORTED;
		k_work_reschedule(&airoc_supp_scan_work, K_NO_WAIT);
	}
#endif
	k_mutex_unlock(&airoc_scan_lock);
}

static K_WORK_DELAYABLE_DEFINE(airoc_scan_abort_timeout_work, airoc_scan_abort_timeout_handler);

/* The caller holds sema_common so the active scan cannot be replaced. */
static void airoc_stop_scan(struct airoc_wifi_data *data)
{
	whd_result_t ret = whd_wifi_stop_scan(airoc_sta_if);
	bool abort_pending;

	if (ret != WHD_SUCCESS) {
		LOG_WRN("Could not stop scan: %u", ret);
	}

	k_mutex_lock(&airoc_scan_lock, K_FOREVER);
	abort_pending = data->scan_native_pending || data->scan_search_pending;
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
	abort_pending = abort_pending || data->supp_scan_state == AIROC_SUPP_SCAN_ABORTING;
#endif
	if (abort_pending) {
		data->scan_abort_deadline = k_uptime_get() + AIROC_WIFI_SCAN_ABORT_TIMEOUT_MS;
		k_work_reschedule(&airoc_scan_abort_timeout_work,
				  K_MSEC(AIROC_WIFI_SCAN_ABORT_TIMEOUT_MS));
	}
	k_mutex_unlock(&airoc_scan_lock);
}

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
static void airoc_clear_scan_results(struct airoc_wifi_data *data)
{
	for (size_t i = 0U; i < data->scan_result_count; i++) {
		whd_mem_free(data->scan_entries[i]);
		data->scan_entries[i] = NULL;
	}

	data->scan_result_count = 0U;
}

static void airoc_cache_scan_result(struct airoc_wifi_data *data, const whd_scan_result_t *sr)
{
	static const uint8_t hidden_ssid[WIFI_SSID_MAX_LEN];
	const whd_ssid_t *ssid = &data->scan_ssids[data->scan_ssid_index];
	const wl_bss_info_t *bss = &sr->bss_info;
	struct wpa_scan_res *result;
	size_t index;
	uint16_t channel;

	if (ssid->length > 0U && (sr->SSID.length != ssid->length ||
				  memcmp(sr->SSID.value, ssid->value, ssid->length) != 0)) {
		return;
	}

	if (sr->SSID.length > sizeof(sr->SSID.value) || sr->ie_len > WHD_PAYLOAD_MTU ||
	    (sr->ie_len > 0U && sr->ie_ptr == NULL)) {
		return;
	}

	for (index = 0U; index < data->scan_result_count; index++) {
		const struct wpa_scan_res *old = data->scan_entries[index];
		const uint8_t *old_ssid;

		if (memcmp(old->bssid, sr->BSSID.octet, ETH_ALEN) != 0) {
			continue;
		}
		old_ssid = get_ie((const uint8_t *)(old + 1), old->ie_len, WLAN_EID_SSID);
		/* Keep a known SSID when a hidden beacon arrives later. */
		if (old_ssid != NULL && old_ssid[1] <= sizeof(hidden_ssid) &&
		    memcmp(old_ssid + 2, hidden_ssid, old_ssid[1]) != 0 &&
		    (memcmp(sr->SSID.value, hidden_ssid, sr->SSID.length) == 0 ||
		     (sr->flags & WHD_SCAN_RESULT_FLAG_BEACON) != 0U)) {
			return;
		}
		break;
	}

	if (index >= ARRAY_SIZE(data->scan_entries)) {
		LOG_DBG("Scan result cache full (%zu entries)", ARRAY_SIZE(data->scan_entries));
		return;
	}

	result = whd_mem_malloc(sizeof(*result) + sr->ie_len);
	if (result == NULL) {
		LOG_WRN("No memory for scan result");
		return;
	}

	memset(result, 0, sizeof(*result));
	result->ie_len = sr->ie_len;
	memcpy(result->bssid, sr->BSSID.octet, ETH_ALEN);
	result->beacon_int = bss->beacon_period;
	result->caps = bss->capability;
	result->snr = bss->SNR;
	result->noise = bss->phy_noise;
	result->level = sr->signal_strength;
	result->flags = WPA_SCAN_LEVEL_DBM | WPA_SCAN_QUAL_INVALID;
	channel = sr->channel != 0U ? sr->channel : bss->ctl_ch;
	result->freq = whd_channel2freq(channel);
	/* WHD releases the event buffer as soon as this callback returns. */
	if (sr->ie_len > 0U) {
		memcpy(result + 1, sr->ie_ptr, sr->ie_len);
	}
	if (index < data->scan_result_count) {
		whd_mem_free(data->scan_entries[index]);
	} else {
		data->scan_result_count++;
	}
	data->scan_entries[index] = result;
}

static void airoc_wifi_supp_scan2_cb(whd_scan_result_t **result_ptr, void *user_data,
				     whd_scan_status_t status)
{
	struct airoc_wifi_data *data = user_data;
	enum airoc_supp_scan_state state;

	if (data == NULL) {
		return;
	}

	k_mutex_lock(&airoc_scan_lock, K_FOREVER);
	state = data->supp_scan_state;
	if (state == AIROC_SUPP_SCAN_ACTIVE && status == WHD_SCAN_INCOMPLETE &&
	    result_ptr != NULL && *result_ptr != NULL) {
		airoc_cache_scan_result(data, *result_ptr);
	} else if ((status == WHD_SCAN_COMPLETED_SUCCESSFULLY || status == WHD_SCAN_ABORTED) &&
		   (state == AIROC_SUPP_SCAN_ACTIVE || state == AIROC_SUPP_SCAN_ABORT_REQUESTED ||
		    state == AIROC_SUPP_SCAN_ABORTING)) {
		data->scan_abort_deadline = 0;
		data->supp_scan_state =
			state == AIROC_SUPP_SCAN_ACTIVE && status == WHD_SCAN_COMPLETED_SUCCESSFULLY
				? AIROC_SUPP_SCAN_COMPLETE
				: AIROC_SUPP_SCAN_ABORTED;
		k_work_reschedule(&airoc_supp_scan_work, K_NO_WAIT);
	}
	k_mutex_unlock(&airoc_scan_lock);
}

static whd_result_t airoc_start_supp_scan(struct airoc_wifi_data *data)
{
	whd_scan_type_t type = data->scan_passive ? WHD_SCAN_TYPE_PASSIVE : WHD_SCAN_TYPE_ACTIVE;

	return whd_wifi_scan(airoc_sta_if, type, WHD_BSS_TYPE_ANY,
			     &data->scan_ssids[data->scan_ssid_index], NULL, NULL, NULL,
			     airoc_wifi_supp_scan2_cb, &data->supp_scan_result, data);
}

static void airoc_supp_scan_work_handler(struct k_work *work)
{
	struct airoc_wifi_data *data = &airoc_wifi_data;
	union wpa_event_data event = {0};
	bool start_next = false;
	bool stop = false;
	bool report = false;
	whd_result_t ret;

	ARG_UNUSED(work);

	/* Serialize firmware commands without blocking the system workqueue. */
	if (k_sem_take(&data->sema_common, K_NO_WAIT) != 0) {
		k_work_reschedule(&airoc_supp_scan_work, K_TICKS(1));
		return;
	}

	k_mutex_lock(&airoc_scan_lock, K_FOREVER);
	if (data->supp_scan_state == AIROC_SUPP_SCAN_ABORT_REQUESTED) {
		data->supp_scan_state = AIROC_SUPP_SCAN_ABORTING;
		stop = true;
	} else if (data->supp_scan_state == AIROC_SUPP_SCAN_COMPLETE &&
		   data->scan_ssid_index + 1U < data->scan_ssid_count) {
		data->scan_ssid_index++;
		data->supp_scan_state = AIROC_SUPP_SCAN_ACTIVE;
		start_next = true;
	} else if (data->supp_scan_state == AIROC_SUPP_SCAN_COMPLETE ||
		   data->supp_scan_state == AIROC_SUPP_SCAN_ABORTED) {
		event.scan_info.aborted = data->supp_scan_state == AIROC_SUPP_SCAN_ABORTED;
		event.scan_info.nl_scan_event = 1;
		data->supp_scan_state = AIROC_SUPP_SCAN_IDLE;
		report = data->scan_report;
	}
	k_mutex_unlock(&airoc_scan_lock);

	if (stop) {
		airoc_stop_scan(data);
	} else if (start_next) {
		ret = airoc_start_supp_scan(data);
		if (ret != WHD_SUCCESS) {
			k_mutex_lock(&airoc_scan_lock, K_FOREVER);
			if (ret == WHD_TIMEOUT &&
			    (data->supp_scan_state == AIROC_SUPP_SCAN_ACTIVE ||
			     data->supp_scan_state == AIROC_SUPP_SCAN_ABORT_REQUESTED)) {
				data->supp_scan_state = AIROC_SUPP_SCAN_ABORT_REQUESTED;
			} else {
				data->supp_scan_state = AIROC_SUPP_SCAN_ABORTED;
			}
			k_mutex_unlock(&airoc_scan_lock);
			k_work_reschedule(&airoc_supp_scan_work, K_NO_WAIT);
		}
	} else if (report) {
		data->airoc_wifi_wpa_supp_dev_callbk_fns.scan_done(data->supp_if_ctx, &event);
	}

	k_sem_give(&data->sema_common);
}

#endif

static int convert_whd_security_to_zephyr(whd_security_t security)
{
	int zephyr_security = WIFI_SECURITY_TYPE_UNKNOWN;

	switch (security) {
	case WHD_SECURITY_OPEN:
		zephyr_security = WIFI_SECURITY_TYPE_NONE;
		break;

	case WHD_SECURITY_WEP_PSK:
	case WHD_SECURITY_WEP_SHARED:
		zephyr_security = WIFI_SECURITY_TYPE_WEP;
		break;

	case WHD_SECURITY_WPA2_WPA_MIXED_PSK:
	case WHD_SECURITY_WPA2_WPA_AES_PSK:
	case WHD_SECURITY_WPA3_WPA2_PSK:
		zephyr_security = WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL;
		break;

	case WHD_SECURITY_WPA2_AES_PSK:
	case WHD_SECURITY_WPA2_MIXED_PSK:
		zephyr_security = WIFI_SECURITY_TYPE_PSK;
		break;

	case WHD_SECURITY_WPA2_AES_PSK_SHA256:
		zephyr_security = WIFI_SECURITY_TYPE_PSK_SHA256;
		break;

	case WHD_SECURITY_WPA3_SAE:
		zephyr_security = WIFI_SECURITY_TYPE_SAE;
		break;

	case WHD_SECURITY_WPA_TKIP_PSK:
	case WHD_SECURITY_WPA_MIXED_PSK:
	case WHD_SECURITY_WPA_AES_PSK:
		zephyr_security = WIFI_SECURITY_TYPE_WPA_PSK;
		break;

	default:
		if ((security & ENTERPRISE_ENABLED) != 0) {
			zephyr_security = WIFI_SECURITY_TYPE_EAP;
		}
		break;
	}
	return zephyr_security;
}

static whd_security_t convert_zephyr_security_to_whd(int security)
{
	whd_security_t whd_security = WIFI_SECURITY_TYPE_UNKNOWN;

	switch (security) {
	case WIFI_SECURITY_TYPE_NONE:
		whd_security = WHD_SECURITY_OPEN;
		break;

	case WIFI_SECURITY_TYPE_WEP:
		whd_security = WHD_SECURITY_WEP_PSK;
		break;

	case WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL:
		whd_security = WHD_SECURITY_WPA3_WPA2_PSK;
		break;

	case WIFI_SECURITY_TYPE_PSK:
		whd_security = WHD_SECURITY_WPA2_AES_PSK;
		break;

	case WIFI_SECURITY_TYPE_PSK_SHA256:
		whd_security = WIFI_SECURITY_TYPE_PSK_SHA256;
		break;

	case WIFI_SECURITY_TYPE_SAE:
		whd_security = WHD_SECURITY_WPA3_SAE;
		break;

	case WIFI_SECURITY_TYPE_WPA_PSK:
		whd_security = WHD_SECURITY_WPA_AES_PSK;
		break;

	default:
		break;
	}
	return whd_security;
}

static uint8_t convert_whd_band_to_zephyr(whd_802_11_band_t band)
{
	uint8_t zephyr_band = WIFI_FREQ_BAND_UNKNOWN;

	switch (band) {
	case WHD_802_11_BAND_2_4GHZ:
		zephyr_band = WIFI_FREQ_BAND_2_4_GHZ;
		break;

	case WHD_802_11_BAND_5GHZ:
		zephyr_band = WIFI_FREQ_BAND_5_GHZ;
		break;

	case WHD_802_11_BAND_6GHZ:
		zephyr_band = WIFI_FREQ_BAND_6_GHZ;
		break;
	}
	return zephyr_band;
}

static void parse_scan_result(whd_scan_result_t *p_whd_result, struct wifi_scan_result *p_zy_result)
{
	if (p_whd_result->SSID.length != 0) {
		p_zy_result->ssid_length = p_whd_result->SSID.length;
		strncpy(p_zy_result->ssid, p_whd_result->SSID.value, p_whd_result->SSID.length);
		p_zy_result->channel = p_whd_result->channel;
		p_zy_result->band = convert_whd_band_to_zephyr(p_whd_result->band);
		p_zy_result->security = convert_whd_security_to_zephyr(p_whd_result->security);
		p_zy_result->rssi = (int8_t)p_whd_result->signal_strength;
		p_zy_result->mac_length = 6;
		memcpy(p_zy_result->mac, &p_whd_result->BSSID, 6);
	}
}

static void scan_callback(whd_scan_result_t **result_ptr, void *user_data, whd_scan_status_t status)
{
	struct airoc_wifi_data *data = user_data;
	whd_scan_result_t whd_scan_result;
	struct wifi_scan_result zephyr_scan_result = {0};
	scan_result_cb_t cb;

	k_mutex_lock(&airoc_scan_lock, K_FOREVER);
	if (!data->scan_native_pending) {
		k_mutex_unlock(&airoc_scan_lock);
		return;
	}
	cb = data->scan_rslt_cb;
	if (status == WHD_SCAN_COMPLETED_SUCCESSFULLY || status == WHD_SCAN_ABORTED) {
		data->scan_abort_deadline = 0;
	}
	k_mutex_unlock(&airoc_scan_lock);
	if (status == WHD_SCAN_COMPLETED_SUCCESSFULLY || status == WHD_SCAN_ABORTED) {
		if (cb != NULL) {
			cb(data->iface, 0, NULL);
		}
		k_mutex_lock(&airoc_scan_lock, K_FOREVER);
		data->scan_rslt_cb = NULL;
		data->scan_native_pending = false;
		k_mutex_unlock(&airoc_scan_lock);
		/* NOTE: It is complete of scan packet, do not need to clean result_ptr,
		 * WHD will release result_ptr buffer
		 */
		return;
	}

	/* We received scan data so process it */
	if (cb != NULL && result_ptr != NULL && *result_ptr != NULL) {
		memcpy(&whd_scan_result, *result_ptr, sizeof(whd_scan_result_t));
		parse_scan_result(&whd_scan_result, &zephyr_scan_result);
		cb(data->iface, 0, &zephyr_scan_result);
		memset(*result_ptr, 0, sizeof(whd_scan_result_t));
	}
}

/*
 * Implement WHD network buffers functions
 */
static whd_result_t airoc_wifi_host_buffer_get(whd_buffer_t *buffer, whd_buffer_dir_t direction,
					       uint16_t size, uint32_t timeout_ms)
{
	ARG_UNUSED(direction);
	ARG_UNUSED(timeout_ms);
	struct net_buf *buf;

	buf = net_buf_alloc_len(&airoc_pool, size, K_NO_WAIT);
	if (buf == NULL) {
		return WHD_BUFFER_ALLOC_FAIL;
	}
	if (buf->size < size) {
		/* net_buf_alloc_len() returned a buffer smaller than requested;
		 * release it before failing or it leaks from airoc_pool.
		 */
		net_buf_unref(buf);
		return WHD_BUFFER_ALLOC_FAIL;
	}

	buf->len = size;
	*buffer = buf;

	return WHD_SUCCESS;
}

static void airoc_wifi_buffer_release(whd_buffer_t buffer, whd_buffer_dir_t direction)
{
	CY_UNUSED_PARAMETER(direction);
	net_buf_unref((struct net_buf *)buffer);
}

static uint8_t *airoc_wifi_buffer_get_current_piece_data_pointer(whd_buffer_t buffer)
{
	CY_ASSERT(buffer != NULL);
	struct net_buf *buf = (struct net_buf *)buffer;

	return (uint8_t *)buf->data;
}

static uint16_t airoc_wifi_buffer_get_current_piece_size(whd_buffer_t buffer)
{
	CY_ASSERT(buffer != NULL);
	struct net_buf *buf = (struct net_buf *)buffer;

	return (uint16_t)buf->len;
}

static whd_result_t airoc_wifi_buffer_set_size(whd_buffer_t buffer, unsigned short size)
{
	CY_ASSERT(buffer != NULL);
	struct net_buf *buf = (struct net_buf *)buffer;

	if (size > buf->len + net_buf_tailroom(buf)) {
		return WHD_BUFFER_SIZE_SET_ERROR;
	}

	buf->len = size;

	return CY_RSLT_SUCCESS;
}

static whd_result_t airoc_wifi_buffer_add_remove_at_front(whd_buffer_t *buffer,
							  int32_t add_remove_amount)
{
	CY_ASSERT(buffer != NULL);
	struct net_buf **buf = (struct net_buf **)buffer;

	if (add_remove_amount > 0) {
		if ((uint32_t)add_remove_amount > (*buf)->len) {
			return WHD_BUFFER_POINTER_MOVE_ERROR;
		}
		net_buf_pull(*buf, add_remove_amount);
	} else if (add_remove_amount < 0) {
		uint32_t amount = (uint32_t)-(int64_t)add_remove_amount;

		if (amount > net_buf_headroom(*buf)) {
			return WHD_BUFFER_POINTER_MOVE_ERROR;
		}
		net_buf_push(*buf, amount);
	}
	return WHD_SUCCESS;
}

static int airoc_mgmt_send(const struct device *dev, struct net_pkt *pkt)
{
	struct airoc_wifi_data *data = dev->data;
	cy_rslt_t ret;
	size_t pkt_len = net_pkt_get_len(pkt);
	struct net_buf *buf = NULL;

	if (pkt_len > sizeof(data->frame_buf)) {
		return -EMSGSIZE;
	}

	/* Read the packet payload */
	if (net_pkt_read(pkt, data->frame_buf, pkt_len) < 0) {
		LOG_ERR("net_pkt_read failed");
		return -EIO;
	}

	/* Allocate Network Buffer from pool with Packet Length + Data Header */
	ret = airoc_wifi_host_buffer_get((whd_buffer_t *)&buf, WHD_NETWORK_TX,
					 pkt_len + sizeof(data_header_t), 0);
	if ((ret != WHD_SUCCESS) || (buf == NULL)) {
		return -EIO;
	}

	/* WHD prepends its private header when sending the Ethernet frame. */
	net_buf_pull(buf, sizeof(data_header_t));

	/* Copy the buffer to network Buffer pointer */
	(void)memcpy(buf->data, data->frame_buf, pkt_len);

	/* WHD owns the buffer, including when its transmit queue is full. */
	ret = whd_network_send_ethernet_data(airoc_if, (void *)buf);
	if (ret != CY_RSLT_SUCCESS) {
		LOG_ERR("whd_network_send_ethernet_data failed");
#if defined(CONFIG_NET_STATISTICS_WIFI)
		data->stats.errors.tx++;
#endif
		return -EIO;
	}

#if defined(CONFIG_NET_STATISTICS_WIFI)
	data->stats.bytes.sent += pkt_len;
	data->stats.pkts.tx++;
#endif

	return 0;
}

static void airoc_wifi_network_process_ethernet_data(whd_interface_t interface, whd_buffer_t buffer)
{
	struct net_pkt *pkt;
	uint8_t *data = whd_buffer_get_current_piece_data_pointer(interface->whd_driver, buffer);
	uint32_t len = whd_buffer_get_current_piece_size(interface->whd_driver, buffer);
	bool net_pkt_unref_flag = false;

	if ((airoc_wifi_iface != NULL) && net_if_flag_is_set(airoc_wifi_iface, NET_IF_UP)) {

		pkt = net_pkt_rx_alloc_with_buffer(airoc_wifi_iface, len, NET_AF_UNSPEC, 0,
						   K_NO_WAIT);

		if (pkt != NULL) {
			if (net_pkt_write(pkt, data, len) < 0) {
				LOG_ERR("Failed to write pkt");
				net_pkt_unref_flag = true;
			}

			if ((net_pkt_unref_flag) || (net_recv_data(airoc_wifi_iface, pkt) < 0)) {
				LOG_ERR("Failed to push received data");
				net_pkt_unref_flag = true;
			}
		} else {
			LOG_ERR("Failed to get net buffer");
		}
	}

	/* Release a packet buffer */
	airoc_wifi_buffer_release(buffer, WHD_NETWORK_RX);

#if defined(CONFIG_NET_STATISTICS_WIFI)
	airoc_wifi_data.stats.bytes.received += len;
	airoc_wifi_data.stats.pkts.rx++;
#endif

	if (net_pkt_unref_flag) {
		net_pkt_unref(pkt);
#if defined(CONFIG_NET_STATISTICS_WIFI)
		airoc_wifi_data.stats.errors.rx++;
#endif
	}
}

static enum ethernet_hw_caps airoc_get_capabilities(const struct device *dev __unused,
						    struct net_if *iface __unused)
{
	return ETHERNET_HW_FILTERING;
}

static int airoc_set_config(const struct device *dev __unused,
			    struct net_if *iface __unused,
			    enum ethernet_config_type type,
			    const struct ethernet_config *config)
{
	whd_mac_t whd_mac_addr;

	switch (type) {
	case ETHERNET_CONFIG_TYPE_FILTER:
		for (int i = 0; i < WHD_ETHER_ADDR_LEN; i++) {
			whd_mac_addr.octet[i] = config->filter.mac_address.addr[i];
		}
		if (config->filter.set) {
			whd_wifi_register_multicast_address(airoc_if, &whd_mac_addr);
		} else {
			whd_wifi_unregister_multicast_address(airoc_if, &whd_mac_addr);
		}
		return 0;
	default:
		break;
	}
	return -ENOTSUP;
}

static void *link_events_handler(whd_interface_t ifp, const whd_event_header_t *event_header,
				 const uint8_t *event_data, void *handler_user_data)
{
	ARG_UNUSED(ifp);
	ARG_UNUSED(handler_user_data);
	struct airoc_wifi_event_t airoc_event = {0};

	airoc_event.is_ap_event = 0;
	airoc_event.whd_event_data = (whd_event_data_t *)whd_mem_malloc(sizeof(whd_event_data_t));

	if (airoc_event.whd_event_data) {
		airoc_event.whd_event_data->event_header =
			(whd_event_header_t *)whd_mem_malloc(sizeof(whd_event_header_t));
		if (airoc_event.whd_event_data->event_header) {
			memcpy(airoc_event.whd_event_data->event_header, event_header,
			       sizeof(whd_event_header_t));
		}

		if (event_header->datalen > 0 && event_data != NULL) {
			airoc_event.whd_event_data->event_data =
				(uint8_t *)whd_mem_malloc(event_header->datalen);
			if (airoc_event.whd_event_data->event_data) {
				memcpy(airoc_event.whd_event_data->event_data, event_data,
				       event_header->datalen);
			}
		} else {
			airoc_event.whd_event_data->event_data = NULL;
		}
	}

	k_msgq_put(&airoc_wifi_msgq, &airoc_event, K_FOREVER);
	return NULL;
}

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
static void airoc_event_handler(whd_event_data_t *event_data)
{
	const struct device *dev = net_if_get_device(airoc_wifi_iface);
	struct airoc_wifi_data *data = dev->data;
	whd_event_header_t *event_header;
	union wpa_event_data event;

	event_header = event_data->event_header;

	switch (event_header->event_type) {
	case WLC_E_SET_SSID:
		LOG_DBG("WLC_E_SET_SSID");
		break;
	case WLC_E_JOIN:
		LOG_DBG("WLC_E_JOIN");
		break;
	case WLC_E_LINK:
		if (event_header->status != WLC_E_STATUS_SUCCESS ||
		    (event_header->flags & BIT(0)) == 0U) {
			if (data->is_sta_connected) {
				data->is_sta_connected = false;
				net_if_dormant_on(airoc_wifi_iface);
				memset(&event, 0, sizeof(event));
				event.disassoc_info.addr = data->bssid;
				data->airoc_wifi_wpa_supp_dev_callbk_fns.disassoc(data->supp_if_ctx,
										  &event);
			}
			break;
		}
		__fallthrough;
	case WLC_E_ASSOC:
	case WLC_E_EAPOL_MSG:
		if (!data->is_sta_connected && event_header->status == WLC_E_STATUS_SUCCESS) {
			data->is_sta_connected = true;
			net_if_dormant_off(airoc_wifi_iface);
			wl_bss_info_t bss;
			whd_security_t security;

			if (event_header->event_type != WLC_E_EAPOL_MSG) {
				memcpy(data->bssid, event_header->addr.octet, sizeof(data->bssid));
			}

			memset(&event, 0, sizeof(event));
			event.assoc_info.addr = data->bssid;
			if (whd_wifi_get_ap_info(airoc_sta_if, &bss, &security) == WHD_SUCCESS) {
				memcpy(data->bssid, bss.BSSID.octet, sizeof(data->bssid));
				event.assoc_info.freq = whd_channel2freq(bss.ctl_ch);
			}

			if (whd_get_assoc_ie_info(airoc_sta_if, &data->assoc_info) == WHD_SUCCESS) {
				event.assoc_info.req_ies = data->assoc_info.req_ies;
				event.assoc_info.req_ies_len = data->assoc_info.req_ies_len;
				event.assoc_info.resp_ies = data->assoc_info.resp_ies;
				event.assoc_info.resp_ies_len = data->assoc_info.resp_ies_len;
			}

			/* The supplicant reports connection success after the WPA handshake. */
			data->airoc_wifi_wpa_supp_dev_callbk_fns.assoc_resp(
				data->supp_if_ctx, &event, WLAN_STATUS_SUCCESS);
		}
		break;
	case WLC_E_DEAUTH_IND:
	case WLC_E_DISASSOC_IND:
		if (data->is_sta_connected) {
			data->is_sta_connected = false;
			net_if_dormant_on(airoc_wifi_iface);
			memset(&event, 0, sizeof(event));
			event.disassoc_info.addr = data->bssid;
			event.disassoc_info.reason_code = event_header->reason;
			data->airoc_wifi_wpa_supp_dev_callbk_fns.disassoc(data->supp_if_ctx,
									  &event);
		}
		break;
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
	case WLC_E_EXT_AUTH_REQ:
		memset(&event, 0, sizeof(event));

		event.external_auth.action = EXT_AUTH_START;
		event.external_auth.ssid_len = data->ssid.length;
		event.external_auth.ssid = data->ssid.value;
		event.external_auth.bssid = data->bssid;
		event.external_auth.key_mgmt_suite = 0x8ac0f00;
		event.external_auth.mld_addr = NULL;

		data->airoc_wifi_wpa_supp_dev_callbk_fns.ext_auth_req(data->supp_if_ctx, &event);
		break;
	case WLC_E_EXT_AUTH_FRAME_RX: {
		const uint8_t *rx = event_data->event_data;
		uint16_t channel;
		uint16_t chanspec;
		int rssi;
		int freq;

		if (rx == NULL || event_header->datalen < sizeof(wl_rx_mgmt_data_t)) {
			break;
		}
		chanspec = sys_get_be16(rx + offsetof(wl_rx_mgmt_data_t, channel));
		rssi = (int32_t)sys_get_be32(rx + offsetof(wl_rx_mgmt_data_t, rssi));
		if (whd_chip_get_chanspec_ctl_channel_num(airoc_sta_if->whd_driver, chanspec,
							  &channel) != WHD_SUCCESS) {
			channel = data->assoc_channel;
		}
		freq = whd_channel2freq(channel);

		data->airoc_wifi_wpa_supp_dev_callbk_fns.mgmt_rx(
			data->supp_if_ctx, rx + sizeof(wl_rx_mgmt_data_t),
			event_header->datalen - sizeof(wl_rx_mgmt_data_t), freq, rssi);
		break;
	}
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT */
	default:
		break;
	}
}

#if defined(CONFIG_IFX_WIFI_SOFTAP_SUPPORT)
static void airoc_ap_event_handler(whd_event_data_t *event_data)
{
	const struct device *dev = net_if_get_device(airoc_wifi_iface);
	struct airoc_wifi_data *data = dev->data;
	whd_event_header_t *event_header = event_data->event_header;

	switch (event_header->event_type) {
	case WLC_E_ASSOC:
		break;
	case WLC_E_ASSOC_IND:
		/* AP mode: New station associated */
		if (data->supp_if_ctx) {
			union wpa_event_data event;
			/* Allocate buffer for station MAC (was memcpy to NULL pointer) */
			u8 *sta_mac = whd_mem_malloc(ETH_ALEN);

			if (!sta_mac) {
				LOG_DBG("Failed to alloc sta_mac");
				break;
			}

			memset(&event, 0, sizeof(event));

			memcpy(sta_mac, event_header->addr.octet, ETH_ALEN);
			event.assoc_info.addr = sta_mac;

			/* For AP mode in wpa_supplicant, we still need to use assoc_resp callback
			 * but we need to ensure the correct MAC address is passed
			 */
			if (data->airoc_wifi_wpa_supp_dev_callbk_fns.assoc_resp) {
				data->airoc_wifi_wpa_supp_dev_callbk_fns.assoc_resp(
					data->supp_if_ctx, &event, WLAN_STATUS_SUCCESS);
			}
			whd_mem_free(sta_mac);
		}
		break;
	case WLC_E_DEAUTH_IND:
	case WLC_E_DISASSOC_IND:
		break;
	default:
		LOG_ERR("Unhandled AP event");
		break;
	}
}
#endif
#endif

static void airoc_event_task(void)
{
	struct airoc_wifi_event_t airoc_event;
	whd_event_header_t event_header;

	while (1) {
		k_msgq_get(&airoc_wifi_msgq, &airoc_event, K_FOREVER);
		if (!airoc_event.whd_event_data) {
			LOG_ERR("airoc_event.whd_event_data is NULL");
			continue;
		}
		memcpy(&event_header, airoc_event.whd_event_data->event_header,
		       sizeof(whd_event_header_t));
		LOG_DBG("Event type in airoc: %d, is_ap_event: %d\n",
			(whd_event_num_t)event_header.event_type, airoc_event.is_ap_event);
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
		if (!airoc_event.is_ap_event) {
			airoc_event_handler(airoc_event.whd_event_data);
		}
#if defined(CONFIG_IFX_WIFI_SOFTAP_SUPPORT)
		else {
			airoc_ap_event_handler(airoc_event.whd_event_data);
		}
#endif
#endif
		switch ((whd_event_num_t)event_header.event_type) {
		case WLC_E_LINK:
			break;

		case WLC_E_DEAUTH_IND:
		case WLC_E_DISASSOC_IND:
			net_if_dormant_on(airoc_wifi_iface);
			break;

		default:
			break;
		}
		if (airoc_event.whd_event_data) {
			if (airoc_event.whd_event_data->event_header) {
				whd_mem_free(airoc_event.whd_event_data->event_header);
			}
			if (airoc_event.whd_event_data->event_data) {
				whd_mem_free(airoc_event.whd_event_data->event_data);
			}
			whd_mem_free(airoc_event.whd_event_data);
		}
	}
}

static void airoc_mgmt_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct airoc_wifi_data *data = dev->data;

	net_eth_set_if_type_wifi(iface);
	data->iface = iface;
	airoc_wifi_iface = iface;
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
	wifi_nm_register_mgd_type_iface(wifi_nm_get_instance("wifi_supplicant"), WIFI_TYPE_STA,
					iface);
#endif
	/* Read WLAN MAC Address */
	if (whd_wifi_get_mac_address(airoc_sta_if, &airoc_sta_if->mac_addr) != WHD_SUCCESS) {
		LOG_ERR("Failed to get mac address");
	} else {
		(void)memcpy(&data->mac_addr, &airoc_sta_if->mac_addr,
			     sizeof(airoc_sta_if->mac_addr));
	}

	/* Assign link local address. */
	if (net_if_set_link_addr(iface, data->mac_addr, 6, NET_LINK_ETHERNET)) {
		LOG_ERR("Failed to set link addr");
	}

	/* Initialize Ethernet L2 stack */
	ethernet_init(iface);

	/* Not currently connected to a network */
	net_if_dormant_on(iface);
}

static int airoc_mgmt_scan(const struct device *dev,
			   struct net_if *iface __unused,
			   struct wifi_scan_params *params,
			   scan_result_cb_t cb)
{
	struct airoc_wifi_data *data = dev->data;
	enum wifi_scan_type scan_type = WIFI_SCAN_TYPE_ACTIVE;
	whd_result_t ret;

	if (params != NULL) {
		scan_type = params->scan_type;
	}

	if (k_sem_take(&data->sema_common, K_MSEC(AIROC_WIFI_WAIT_SEMA_MS)) != 0) {
		return -EAGAIN;
	}

	k_mutex_lock(&airoc_scan_lock, K_FOREVER);
	if (airoc_scan_busy(data)) {
		k_mutex_unlock(&airoc_scan_lock);
		k_sem_give(&data->sema_common);
		return -EINPROGRESS;
	}
	data->scan_rslt_cb = cb;
	data->scan_native_pending = true;
	memset(&data->scan_result, 0, sizeof(whd_scan_result_t));
	k_mutex_unlock(&airoc_scan_lock);

	ret = whd_wifi_scan(airoc_sta_if, scan_type, WHD_BSS_TYPE_ANY, NULL, NULL, NULL, NULL,
			    scan_callback, &data->scan_result, data);
	if (ret != WHD_SUCCESS) {
		LOG_ERR("Failed to start scan");
		k_mutex_lock(&airoc_scan_lock, K_FOREVER);
		data->scan_rslt_cb = NULL;
		if (ret != WHD_TIMEOUT) {
			data->scan_native_pending = false;
		}
		k_mutex_unlock(&airoc_scan_lock);
		if (ret == WHD_TIMEOUT) {
			airoc_stop_scan(data);
		}
		k_sem_give(&data->sema_common);
		return -EAGAIN;
	}

	k_sem_give(&data->sema_common);
	return 0;
}

static bool is_invalid_security(int security, uint8_t psk_length)
{
	return ((security == WIFI_SECURITY_TYPE_NONE) && (psk_length > 0));
}

static int airoc_mgmt_connect(const struct device *dev,
			      struct net_if *iface,
			      struct wifi_connect_req_params *params)
{
	struct airoc_wifi_data *data = (struct airoc_wifi_data *)dev->data;
	int ret = 0;
	whd_scan_result_t usr_result = {0};
	const uint8_t *security_key;
	uint8_t key_length;

	if (k_sem_take(&data->sema_common, K_MSEC(AIROC_WIFI_WAIT_SEMA_MS)) != 0) {
		return -EAGAIN;
	}

	if (data->is_sta_connected) {
		LOG_ERR("Already connected");
		/* Reject duplicate requests without reporting that the active
		 * connection failed or changing its operational state.
		 */
		k_sem_give(&data->sema_common);
		return -EALREADY;
	}

	if (data->is_ap_up) {
		LOG_ERR("Network interface is busy AP. Please first disable AP.");
		ret = -EBUSY;
		goto error;
	}

	usr_result.SSID.length = params->ssid_length;
	memcpy(usr_result.SSID.value, params->ssid, params->ssid_length);
	usr_result.security = convert_zephyr_security_to_whd(params->security);

	if (is_invalid_security(params->security, params->psk_length)) {
		whd_result_t scan_ret;

		k_mutex_lock(&airoc_scan_lock, K_FOREVER);
		if (airoc_scan_busy(data)) {
			k_mutex_unlock(&airoc_scan_lock);
			ret = -EBUSY;
			goto error;
		}
		data->scan_search_pending = true;
		data->scan_search_security = WHD_SECURITY_UNKNOWN;
		data->scan_search_ssid = usr_result.SSID;
		k_sem_reset(&data->sema_scan);
		k_mutex_unlock(&airoc_scan_lock);

		scan_ret = whd_wifi_scan(airoc_sta_if, WHD_SCAN_TYPE_ACTIVE, WHD_BSS_TYPE_ANY,
					 &data->scan_search_ssid, NULL, NULL, NULL,
					 airoc_wifi_scan_cb_search, &data->scan_result, data);
		if (scan_ret != WHD_SUCCESS) {
			LOG_ERR("Failed start scan");
			if (scan_ret == WHD_TIMEOUT) {
				airoc_stop_scan(data);
			} else {
				k_mutex_lock(&airoc_scan_lock, K_FOREVER);
				data->scan_search_pending = false;
				k_mutex_unlock(&airoc_scan_lock);
			}
			ret = -EAGAIN;
			goto error;
		}

		if (k_sem_take(&airoc_wifi_data.sema_scan, K_MSEC(AIROC_WIFI_SCAN_TIMEOUT_MS)) !=
		    0) {
			airoc_stop_scan(data);
			ret = -EAGAIN;
			goto error;
		}
		usr_result.security = data->scan_search_security;
	}

	if (usr_result.security == WHD_SECURITY_UNKNOWN) {
		ret = -EAGAIN;
		LOG_ERR("Could not scan device");
		goto error;
	}

	if (usr_result.security == WHD_SECURITY_WPA3_WPA2_PSK) {
		LOG_WRN("Given security is WPA2-WPA3 mixed, selecting WPA2-AES");
		usr_result.security = WHD_SECURITY_WPA2_AES_PSK;
	}

	if (usr_result.security == WHD_SECURITY_WPA3_SAE) {
		security_key = params->sae_password;
		key_length = params->sae_password_length;
	} else {
		security_key = params->psk;
		key_length = params->psk_length;
	}

	/* Connect to the network */
	if (whd_wifi_join(airoc_sta_if, &usr_result.SSID, usr_result.security,
			  security_key, key_length) != WHD_SUCCESS) {
		LOG_ERR("Failed to connect with network");

		ret = -EAGAIN;
		goto error;
	}

error:
	if (ret < 0) {
		net_if_dormant_on(iface);
	} else {
		net_if_dormant_off(iface);
		data->is_sta_connected = true;
#if defined(CONFIG_WIFI_STA_AUTO_DHCPV4)
		net_dhcpv4_restart(iface);
#endif /* defined(CONFIG_WIFI_STA_AUTO_DHCPV4) */
	}

	wifi_mgmt_raise_connect_result_event(iface, ret);
	k_sem_give(&data->sema_common);
	return ret;
}

static int airoc_mgmt_disconnect(const struct device *dev, struct net_if *iface)
{
	int ret = 0;
	struct airoc_wifi_data *data = (struct airoc_wifi_data *)dev->data;

	if (k_sem_take(&data->sema_common, K_MSEC(AIROC_WIFI_WAIT_SEMA_MS)) != 0) {
		return -EAGAIN;
	}

	if (whd_wifi_leave(airoc_sta_if) != WHD_SUCCESS) {
		ret = -EAGAIN;
	} else {
		data->is_sta_connected = false;
		net_if_dormant_on(iface);
	}

	wifi_mgmt_raise_disconnect_result_event(iface, ret);
	k_sem_give(&data->sema_common);

	return ret;
}

static void *airoc_wifi_ap_link_events_handler(whd_interface_t ifp,
					       const whd_event_header_t *event_header,
					       const uint8_t *event_data, void *handler_user_data)
{
	struct airoc_wifi_event_t airoc_event = {0};

	airoc_event.is_ap_event = 1;
	airoc_event.whd_event_data = (whd_event_data_t *)whd_mem_malloc(sizeof(whd_event_data_t));

	if (airoc_event.whd_event_data) {
		airoc_event.whd_event_data->event_header =
			(whd_event_header_t *)whd_mem_malloc(sizeof(whd_event_header_t));
		if (airoc_event.whd_event_data->event_header) {
			memcpy(airoc_event.whd_event_data->event_header, event_header,
			       sizeof(whd_event_header_t));
		}

		if (event_header->datalen > 0 && event_data != NULL) {
			airoc_event.whd_event_data->event_data =
				(uint8_t *)whd_mem_malloc(event_header->datalen);
			if (airoc_event.whd_event_data->event_data) {
				memcpy(airoc_event.whd_event_data->event_data, event_data,
				       event_header->datalen);
			}
		} else {
			airoc_event.whd_event_data->event_data = NULL;
		}
	}
	k_msgq_put(&airoc_wifi_msgq, &airoc_event, K_FOREVER);

	return NULL;
}

static int airoc_mgmt_ap_enable(const struct device *dev,
				struct net_if *iface,
				struct wifi_connect_req_params *params)
{
	struct airoc_wifi_data *data = dev->data;
	whd_security_t security;
	whd_ssid_t ssid;
	uint16_t chanspec;
	int ret = 0;

	if (k_sem_take(&data->sema_common, K_MSEC(AIROC_WIFI_WAIT_SEMA_MS)) != 0) {
		return -EAGAIN;
	}

	if (data->is_sta_connected) {
		LOG_ERR("Network interface is busy in STA mode. Please first disconnect STA.");
		ret = -EBUSY;
		goto error;
	}

	if (data->is_ap_up) {
		LOG_ERR("Already AP is on - first disable");
		ret = -EAGAIN;
		goto error;
	}

	if (!data->second_interface_init) {
		if (whd_add_secondary_interface(data->whd_drv, NULL, &airoc_ap_if) !=
		    CY_RSLT_SUCCESS) {
			LOG_ERR("Error Unable to bring up the whd secondary interface");
			ret = -EAGAIN;
			goto error;
		}
		data->second_interface_init = true;
	}

	ssid.length = params->ssid_length;
	memcpy(ssid.value, params->ssid, ssid.length);

	/* make sure to set valid channels for 2G and 5G:
	 * - 2G channels from 1 to 11,
	 * - 5G channels from 36 to 165
	 */
	if ((params->channel > 0) && (params->channel < 12)) {
		chanspec = params->channel | GET_C_VAR(airoc_ap_if->whd_driver, CHANSPEC_BAND_2G);
	} else if ((params->channel > 35) && (params->channel < 166)) {
		chanspec = params->channel | GET_C_VAR(airoc_ap_if->whd_driver, CHANSPEC_BAND_5G);
	} else {
		chanspec = 1 | GET_C_VAR(airoc_ap_if->whd_driver, CHANSPEC_BAND_2G);
		LOG_WRN("Discard of setting unsupported channel: %u (will set 1)", params->channel);
	}

	switch (params->bandwidth) {
	case WIFI_FREQ_BANDWIDTH_20MHZ:
		chanspec |= GET_C_VAR(airoc_ap_if->whd_driver, CHANSPEC_BW_20);
		break;
	case WIFI_FREQ_BANDWIDTH_40MHZ:
		chanspec |= GET_C_VAR(airoc_ap_if->whd_driver, CHANSPEC_BW_40);
		break;
	case WIFI_FREQ_BANDWIDTH_80MHZ:
		chanspec |= GET_C_VAR(airoc_ap_if->whd_driver, CHANSPEC_BW_80);
		break;
	default:
		chanspec |= GET_C_VAR(airoc_ap_if->whd_driver, CHANSPEC_BW_20);
		LOG_WRN("Discard of setting unsupported bandwidth: %u (will set 20MHz)",
			params->bandwidth);
		break;
	}

	switch (params->security) {
	case WIFI_SECURITY_TYPE_NONE:
		security = WHD_SECURITY_OPEN;
		break;
	case WIFI_SECURITY_TYPE_PSK:
		security = WHD_SECURITY_WPA2_AES_PSK;
		break;
	case WIFI_SECURITY_TYPE_SAE:
		security = WHD_SECURITY_WPA3_SAE;
		break;
	default:
		goto error;
	}

	if (whd_wifi_init_ap(airoc_ap_if, &ssid, security, (const uint8_t *)params->psk,
			     params->psk_length, chanspec) != 0) {
		LOG_ERR("Failed to init whd ap interface");
		ret = -EAGAIN;
		goto error;
	}

	if (whd_wifi_start_ap(airoc_ap_if) != 0) {
		LOG_ERR("Failed to start whd ap interface");
		ret = -EAGAIN;
		goto error;
	}

	/* set event handler */
	if (whd_management_set_event_handler(airoc_ap_if, ap_link_events,
					     airoc_wifi_ap_link_events_handler, NULL,
					     &ap_event_handler_index) != 0) {
		whd_wifi_stop_ap(airoc_ap_if);
		ret = -EAGAIN;
		goto error;
	}

	data->is_ap_up = true;
	airoc_if = airoc_ap_if;
	net_if_dormant_off(iface);
error:

	k_sem_give(&data->sema_common);
	return ret;
}

#if defined(CONFIG_NET_STATISTICS_WIFI)
static int airoc_mgmt_wifi_stats(const struct device *dev,
				 struct net_if *iface __unused,
				 struct net_stats_wifi *stats)
{
	struct airoc_wifi_data *data = dev->data;

	stats->bytes.received = data->stats.bytes.received;
	stats->bytes.sent = data->stats.bytes.sent;
	stats->pkts.rx = data->stats.pkts.rx;
	stats->pkts.tx = data->stats.pkts.tx;
	stats->errors.rx = data->stats.errors.rx;
	stats->errors.tx = data->stats.errors.tx;
	stats->broadcast.rx = data->stats.broadcast.rx;
	stats->broadcast.tx = data->stats.broadcast.tx;
	stats->multicast.rx = data->stats.multicast.rx;
	stats->multicast.tx = data->stats.multicast.tx;
	stats->sta_mgmt.beacons_rx = data->stats.sta_mgmt.beacons_rx;
	stats->sta_mgmt.beacons_miss = data->stats.sta_mgmt.beacons_miss;

	return 0;
}
#endif

static int airoc_mgmt_ap_disable(const struct device *dev, struct net_if *iface)
{
	cy_rslt_t whd_ret;
	struct airoc_wifi_data *data = dev->data;

	if (k_sem_take(&data->sema_common, K_MSEC(AIROC_WIFI_WAIT_SEMA_MS)) != 0) {
		return -EAGAIN;
	}

	if (whd_wifi_deregister_event_handler(airoc_ap_if, ap_event_handler_index)) {
		LOG_ERR("Can't whd_wifi_deregister_event_handler");
	}

	whd_ret = whd_wifi_stop_ap(airoc_ap_if);
	if (whd_ret == CY_RSLT_SUCCESS) {
		data->is_ap_up = false;
		airoc_if = airoc_sta_if;
		net_if_dormant_on(iface);
	} else {
		LOG_ERR("Can't stop wifi ap: %u", whd_ret);
	}

	k_sem_give(&data->sema_common);

	if (whd_ret != CY_RSLT_SUCCESS) {
		return -ENODEV;
	}

	return 0;
}

static int airoc_iface_status(const struct device *dev,
			      struct net_if *iface __unused,
			      struct wifi_iface_status *status)
{
	struct airoc_wifi_data *data = dev->data;
	whd_result_t result;
	wl_bss_info_t bss_info;
	whd_security_t security_info = 0;
	uint32_t wpa_data_rate_value = 0;
	uint32_t join_status;

	if (airoc_if == NULL) {
		return -ENOTSUP;
	}

	status->iface_mode =
		(data->is_ap_up ? WIFI_MODE_AP
				: (data->is_sta_connected ? WIFI_MODE_INFRA : WIFI_MODE_UNKNOWN));

	join_status = whd_wifi_is_ready_to_transceive(airoc_if);

	if (join_status == WHD_SUCCESS) {
		status->state = WIFI_STATE_COMPLETED;
	} else if (join_status == WHD_JOIN_IN_PROGRESS) {
		status->state = WIFI_STATE_ASSOCIATING;
	} else if (join_status == WHD_NOT_KEYED) {
		status->state = WIFI_STATE_AUTHENTICATING;
	} else {
		status->state = WIFI_STATE_DISCONNECTED;
	}

	result = whd_wifi_get_ap_info(airoc_if, &bss_info, &security_info);

	if (result == WHD_SUCCESS) {
		memcpy(&(status->bssid[0]), &(bss_info.BSSID), sizeof(whd_mac_t));

		whd_wifi_get_channel(airoc_if, (int *)&status->channel);

		status->band = (status->channel <= CH_MAX_2G_CHANNEL) ? WIFI_FREQ_BAND_2_4_GHZ
								      : WIFI_FREQ_BAND_5_GHZ;

		status->rssi = (int)bss_info.RSSI;

		status->ssid_len = bss_info.SSID_len;
		strncpy(status->ssid, bss_info.SSID, status->ssid_len);

		status->security = convert_whd_security_to_zephyr(security_info);

		status->beacon_interval = (unsigned short)bss_info.beacon_period;
		status->dtim_period = (unsigned char)bss_info.dtim_period;

		status->twt_capable = false;
	}

	whd_wifi_get_ioctl_value(airoc_if, WLC_GET_RATE, &wpa_data_rate_value);
	status->current_phy_tx_rate = wpa_data_rate_value;

	/* Unbelievably, this appears to be the only way to determine the phy mode with
	 *  the whd SDK that we're currently using. Note that the logic below is only valid on
	 *  devices that are limited to the 2.4Ghz band. Other versions of the SDK and chip
	 * evidently allow one to obtain a phy_mode value directly from bss_info
	 */
	if (wpa_data_rate_value > 54) {
		status->link_mode = WIFI_4;
	} else if (wpa_data_rate_value == 6 || wpa_data_rate_value == 9 ||
		   wpa_data_rate_value == 12 || wpa_data_rate_value == 18 ||
		   wpa_data_rate_value == 24 || wpa_data_rate_value == 36 ||
		   wpa_data_rate_value == 48 || wpa_data_rate_value == 54) {
		status->link_mode = WIFI_3;
	} else {
		status->link_mode = WIFI_1;
	}

	return 0;
}

static int airoc_init(const struct device *dev)
{
	int ret;
	cy_rslt_t whd_ret;
	struct airoc_wifi_data *data = dev->data;

	whd_ret = airoc_wifi_init_primary(dev, &airoc_sta_if, &airoc_wifi_netif_if_default,
					  &airoc_wifi_buffer_if_default);
	if (whd_ret != CY_RSLT_SUCCESS) {
		LOG_ERR("airoc_wifi_init_primary failed ret = %d \r\n", whd_ret);
		return -EAGAIN;
	}
	airoc_if = airoc_sta_if;

	whd_ret = whd_management_set_event_handler(
		airoc_sta_if, sta_link_events, link_events_handler, NULL, &sta_event_handler_index);
	if (whd_ret != CY_RSLT_SUCCESS) {
		LOG_ERR("whd_management_set_event_handler failed ret = %d \r\n", whd_ret);
		ret = -EAGAIN;
		goto fail;
	}

	ret = k_sem_init(&data->sema_common, 1, 1);
	if (ret != 0) {
		LOG_ERR("k_sem_init(sema_common) failure");
		goto fail;
	}

	ret = k_sem_init(&data->sema_scan, 0, 1);
	if (ret != 0) {
		LOG_ERR("k_sem_init(sema_scan) failure");
		goto fail;
	}

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
	data->assoc_info.req_ies = whd_mem_malloc(AIROC_WIFI_ASSOC_INFO_MAX_SIZE);
	data->assoc_info.resp_ies = whd_mem_malloc(AIROC_WIFI_ASSOC_INFO_MAX_SIZE);
	data->mgmt_tx_data = whd_mem_malloc(AIROC_WIFI_MGMT_TX_MAX_SIZE);
	if (!data->assoc_info.req_ies || !data->assoc_info.resp_ies || !data->mgmt_tx_data) {
		if (data->assoc_info.req_ies) {
			whd_mem_free(data->assoc_info.req_ies);
		}

		if (data->assoc_info.resp_ies) {
			whd_mem_free(data->assoc_info.resp_ies);
		}

		if (data->mgmt_tx_data) {
			whd_mem_free(data->mgmt_tx_data);
		}

		LOG_ERR("assoc_info allocation memory failure");
		ret = -ENOMEM;
		goto fail;
	}
#endif

	k_tid_t tid = k_thread_create(
		&airoc_wifi_event_thread, airoc_wifi_event_stack,
		CONFIG_AIROC_WIFI_EVENT_TASK_STACK_SIZE, (k_thread_entry_t)airoc_event_task, NULL,
		NULL, NULL, CONFIG_AIROC_WIFI_EVENT_TASK_PRIO, K_INHERIT_PERMS, K_NO_WAIT);

	k_thread_name_set(tid, "airoc_event");

	return 0;

fail:
	airoc_sta_if = NULL;
	airoc_if = NULL;
	return ret;
}

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
void *airoc_wifi_wpa_supp_dev_init(void *supp_drv_if_ctx, const char *iface_name,
				   struct zep_wpa_supp_dev_callbk_fns *callbk_fns)
{
	const struct device *dev = device_get_binding(iface_name);

	if (dev == NULL) {
		LOG_ERR("Failed to get device, NULL");
		return NULL;
	}

	struct airoc_wifi_data *data = (struct airoc_wifi_data *)dev->data;

	whd_wifi_read_fw_capabilities(airoc_sta_if);
	data->supp_if_ctx = supp_drv_if_ctx;
	whd_mem_memset(&data->capa, 0, sizeof(struct wpa_driver_capa));
	memcpy(&data->airoc_wifi_wpa_supp_dev_callbk_fns, callbk_fns,
	       sizeof(data->airoc_wifi_wpa_supp_dev_callbk_fns));
	return data;
}

int airoc_wifi_wpa_supp_get_capa(void *if_priv, struct wpa_driver_capa *capa)
{
	uint32_t fwcap;
	uint32_t sup_wpa;
	whd_result_t ret;

	ret = whd_wifi_get_fwcap(airoc_sta_if, &fwcap);
	if (ret != WHD_SUCCESS) {
		return -EIO;
	}

	memset(capa, 0, sizeof(*capa));

	capa->key_mgmt = WPA_DRIVER_CAPA_KEY_MGMT_WPA | WPA_DRIVER_CAPA_KEY_MGMT_WPA2 |
			 WPA_DRIVER_CAPA_KEY_MGMT_WPA_PSK | WPA_DRIVER_CAPA_KEY_MGMT_WPA2_PSK |
			 WPA_DRIVER_CAPA_KEY_MGMT_SAE | WPA_DRIVER_CAPA_KEY_MGMT_802_1X_SHA256 |
			 WPA_DRIVER_CAPA_KEY_MGMT_PSK_SHA256;

	capa->enc = WPA_DRIVER_CAPA_ENC_WEP40 | WPA_DRIVER_CAPA_ENC_WEP104 |
		    WPA_DRIVER_CAPA_ENC_TKIP | WPA_DRIVER_CAPA_ENC_CCMP |
		    WPA_DRIVER_CAPA_ENC_CCMP_256 | WPA_DRIVER_CAPA_ENC_GCMP |
		    WPA_DRIVER_CAPA_ENC_GCMP_256 | WPA_DRIVER_CAPA_ENC_BIP |
		    WPA_DRIVER_CAPA_ENC_BIP_GMAC_128 | WPA_DRIVER_CAPA_ENC_BIP_GMAC_256 |
		    WPA_DRIVER_CAPA_ENC_BIP_CMAC_256;

	capa->auth = WPA_DRIVER_AUTH_OPEN | WPA_DRIVER_AUTH_SHARED;

	capa->flags = WPA_DRIVER_FLAGS_KEY_MGMT_OFFLOAD | WPA_DRIVER_FLAGS_SAE |
		      WPA_DRIVER_FLAGS_SET_KEYS_AFTER_ASSOC_DONE;

	if ((fwcap & (BIT(WHD_FWCAP_SAE) | BIT(WHD_FWCAP_SAE_EXT))) == 0U) {
		capa->key_mgmt &= ~WPA_DRIVER_CAPA_KEY_MGMT_SAE;
		capa->flags &= ~WPA_DRIVER_FLAGS_SAE;
	}

	if ((fwcap & BIT(WHD_FWCAP_GCMP)) == 0U) {
		capa->enc &= ~(WPA_DRIVER_CAPA_ENC_GCMP | WPA_DRIVER_CAPA_ENC_GCMP_256 |
			       WPA_DRIVER_CAPA_ENC_BIP_GMAC_128 | WPA_DRIVER_CAPA_ENC_BIP_GMAC_256);
	}

	ret = whd_wifi_get_iovar_value(airoc_sta_if, IOVAR_STR_SUP_WPA, &sup_wpa);
	if (ret == WHD_WLAN_UNSUPPORTED) {
		capa->flags &= ~WPA_DRIVER_FLAGS_KEY_MGMT_OFFLOAD;
	} else if (ret != WHD_SUCCESS) {
		return -EIO;
	}

#if defined(CONFIG_IFX_WIFI_SOFTAP_SUPPORT)
	capa->flags |= WPA_DRIVER_FLAGS_AP;
	capa->flags |= WPA_DRIVER_FLAGS_AP_MLME;
	capa->flags |= WPA_DRIVER_FLAGS_AP_TEARDOWN_SUPPORT;
	capa->flags |= WPA_DRIVER_FLAGS_AP_CSA;
	capa->flags2 |= WPA_DRIVER_FLAGS2_AP_SME;
#endif

	return WHD_SUCCESS;
}

int airoc_wifi_wpa_supp_get_conn_info(void *if_priv, struct wpa_conn_info *info)
{
	int ret = WHD_SUCCESS;
	wl_bss_info_t bss_info;
	whd_security_t security_info = 0;

	if (!if_priv || !info) {
		LOG_ERR("%s Invalid params", __func__);
		return -EINVAL;
	}

	ret = whd_wifi_get_ap_info(airoc_if, &bss_info, &security_info);
	if (ret == WHD_SUCCESS) {
		info->beacon_interval = bss_info.beacon_period;
		info->dtim_period = bss_info.dtim_period;
		info->twt_capable = false;
	}

	return ret;
}

int airoc_wifi_wpa_supp_signal_poll(void *if_priv, struct wpa_signal_info *si, unsigned char *bssid)
{
	int ret = WHD_SUCCESS;
	wl_bss_info_t bss_info;
	whd_security_t security_info = 0;
	uint32_t tx_rate;

	if (!if_priv || !si || !bssid) {
		LOG_ERR("%s: Invalid params", __func__);
		return -EINVAL;
	}

	ret = whd_wifi_get_ap_info(airoc_if, &bss_info, &security_info);
	if (ret == WHD_SUCCESS) {
		si->data.signal = bss_info.RSSI;
		si->current_noise = bss_info.phy_noise;
		si->frequency = whd_channel2freq(bss_info.ctl_ch);
	}

	ret = whd_wifi_get_ioctl_value(airoc_if, WLC_GET_RATE, &tx_rate);
	if (ret == WHD_SUCCESS) {
		/* The data rate received is in units of 500Kbits per sec, convert
		 * to Kbits per sec.
		 */
		si->data.current_tx_rate = tx_rate * AIROC_WIFI_TX_BIT_RATE_CONVERTER;
	}

	return ret;
}

int airoc_wifi_wpa_supp_scan2(void *priv, struct wpa_driver_scan_params *params)
{
	struct airoc_wifi_data *data = priv;
	whd_result_t ret;

	if (data == NULL || params == NULL || params->num_ssids > ARRAY_SIZE(data->scan_ssids)) {
		return -EINVAL;
	}

	for (size_t i = 0U; i < params->num_ssids; i++) {
		if (params->ssids[i].ssid != NULL &&
		    params->ssids[i].ssid_len > sizeof(data->scan_ssids[0].value)) {
			return -EINVAL;
		}
	}

	if (k_sem_take(&data->sema_common, K_NO_WAIT) != 0) {
		return -EBUSY;
	}

	k_mutex_lock(&airoc_scan_lock, K_FOREVER);
	if (airoc_scan_busy(data)) {
		k_mutex_unlock(&airoc_scan_lock);
		k_sem_give(&data->sema_common);
		return -EBUSY;
	}

	airoc_clear_scan_results(data);
	memset(data->scan_ssids, 0, sizeof(data->scan_ssids));
	for (size_t i = 0U; i < params->num_ssids; i++) {
		if (params->ssids[i].ssid != NULL && params->ssids[i].ssid_len > 0U) {
			data->scan_ssids[i].length = params->ssids[i].ssid_len;
			memcpy(data->scan_ssids[i].value, params->ssids[i].ssid,
			       data->scan_ssids[i].length);
		}
	}
	data->scan_ssid_index = 0U;
	data->scan_passive = params->num_ssids == 0U;
	data->scan_ssid_count = MAX(1U, params->num_ssids);
	data->scan_report = false;
	data->supp_scan_state = AIROC_SUPP_SCAN_ACTIVE;
	k_mutex_unlock(&airoc_scan_lock);

	ret = airoc_start_supp_scan(data);
	if (ret == WHD_SUCCESS) {
		data->airoc_wifi_wpa_supp_dev_callbk_fns.scan_start(data->supp_if_ctx);
		k_mutex_lock(&airoc_scan_lock, K_FOREVER);
		data->scan_report = true;
		k_mutex_unlock(&airoc_scan_lock);
	} else {
		k_mutex_lock(&airoc_scan_lock, K_FOREVER);
		if (ret == WHD_TIMEOUT &&
		    (data->supp_scan_state == AIROC_SUPP_SCAN_ACTIVE ||
		     data->supp_scan_state == AIROC_SUPP_SCAN_ABORT_REQUESTED)) {
			data->supp_scan_state = AIROC_SUPP_SCAN_ABORT_REQUESTED;
			k_work_reschedule(&airoc_supp_scan_work, K_NO_WAIT);
		} else {
			data->supp_scan_state = AIROC_SUPP_SCAN_IDLE;
		}
		airoc_clear_scan_results(data);
		k_mutex_unlock(&airoc_scan_lock);
	}
	k_sem_give(&data->sema_common);
	return ret == WHD_SUCCESS ? 0 : -EAGAIN;
}

int airoc_wifi_wpa_supp_scan_abort(void *if_priv)
{
	struct airoc_wifi_data *data = if_priv;

	if (data == NULL) {
		return -EINVAL;
	}
	k_mutex_lock(&airoc_scan_lock, K_FOREVER);
	if (data->supp_scan_state == AIROC_SUPP_SCAN_ACTIVE) {
		data->supp_scan_state = AIROC_SUPP_SCAN_ABORT_REQUESTED;
		k_work_reschedule(&airoc_supp_scan_work, K_NO_WAIT);
	} else if (data->supp_scan_state == AIROC_SUPP_SCAN_COMPLETE) {
		data->supp_scan_state = AIROC_SUPP_SCAN_ABORTED;
		k_work_reschedule(&airoc_supp_scan_work, K_NO_WAIT);
	}
	k_mutex_unlock(&airoc_scan_lock);
	return 0;
}

int airoc_wifi_wpa_supp_get_scan_results2(void *if_priv)
{
	struct airoc_wifi_data *data = if_priv;
	struct zep_drv_if_ctx *if_ctx;

	if (data == NULL) {
		return -EINVAL;
	}

	if_ctx = data->supp_if_ctx;
	if (if_ctx == NULL || if_ctx->scan_res2 == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&airoc_scan_lock, K_FOREVER);
	if (data->supp_scan_state != AIROC_SUPP_SCAN_IDLE) {
		k_mutex_unlock(&airoc_scan_lock);
		return -EBUSY;
	}

	if (data->scan_result_count == 0U) {
		/* An empty result list still completes the hostap response. */
		if_ctx->scan_res2_get_in_prog = false;
		k_sem_give(&if_ctx->drv_resp_sem);
	} else {
		for (size_t i = 0U; i < data->scan_result_count; i++) {
			data->airoc_wifi_wpa_supp_dev_callbk_fns.scan_res(
				data->supp_if_ctx, data->scan_entries[i],
				i + 1U < data->scan_result_count);
		}
	}

	/* The hostap callback copies each result before returning. */
	airoc_clear_scan_results(data);
	k_mutex_unlock(&airoc_scan_lock);
	return 0;
}

int airoc_wifi_wpa_supp_set_key(void *if_priv, const unsigned char *ifname, enum wpa_alg alg,
				const unsigned char *addr, int key_idx, int set_tx,
				const unsigned char *seq, size_t seq_len, const unsigned char *key,
				size_t key_len, enum key_flag key_flag)
{
	int ret = WHD_SUCCESS;
	int32_t val = 0;
	int32_t wsec = 0;
	struct airoc_wifi_data *data = (struct airoc_wifi_data *)if_priv;
	struct whd_wpa_assoc_security *sec = &(data->assoc_sec);
	wl_wsec_key_t wsec_key;

	uint32_t algos = 0, mask = 0;

	whd_driver_t whd_driver = airoc_sta_if->whd_driver;

	memset(&wsec_key, 0, sizeof(wsec_key));

	LOG_DBG("%s: (%s) alg=%d addr=%p key_idx=%d "
		"set_tx=%d seq_len=%lu key_len=%lu key_flag=0x%x\n",
		__func__, ifname, alg, addr, key_idx, set_tx, (unsigned long)seq_len,
		(unsigned long)key_len, key_flag);

	if (check_key_flag(key_flag)) {
		LOG_ERR("%s: invalid key_flag", __func__);
		ret = -EINVAL;
		return ret;
	}

	if ((alg == WPA_ALG_CCMP || alg == WPA_ALG_CCMP_256) &&
	    key_flag == KEY_FLAG_PAIRWISE_RX_TX) {
		wsec_key.index = htod32(key_idx);
		if (!ETHER_ISMULTI(addr)) {
			memcpy((char *)&wsec_key.ea, (const void *)addr, ETHER_ADDR_LEN);
		}
		wsec_key.len = htod32(key_len);
		if (wsec_key.len > sizeof(wsec_key.data)) {
			LOG_ERR("Invalid key length %zu", key_len);
			ret = -EAGAIN;
			return ret;
		}
		memcpy(wsec_key.data, key, wsec_key.len);
		if (seq && seq_len == 6) {
			const uint8_t *ivptr;

			ivptr = (const uint8_t *)seq;
			wsec_key.rxiv.hi =
				(ivptr[5] << 24) | (ivptr[4] << 16) | (ivptr[3] << 8) | ivptr[2];
			wsec_key.rxiv.lo = (ivptr[1] << 8) | ivptr[0];
			wsec_key.iv_initialized = 1;
		}
		wsec_key.algo = htod32(CRYPTO_ALGO_AES_CCM);
		swap_key_from_host(&wsec_key);
		k_sleep(K_MSEC(10));
		ret = whd_wifi_set_iovar_buffer(airoc_sta_if, "wsec_key", &wsec_key,
						sizeof(wsec_key));
		if (ret != WHD_SUCCESS) {
			LOG_ERR("wsec_key fail ret = %d", ret);
			return ret;
		}
		goto exit;
	}
	wsec_key.index = htod32(key_idx);
	wsec_key.len = htod32(key_len);
	whd_mem_memcpy(wsec_key.data, key, key_len);
	wsec_key.flags = htod32(WL_PRIMARY_KEY);

	switch (alg) {
	case WPA_ALG_NONE:
		wsec_key.algo = htod32(CRYPTO_ALGO_OFF);
		break;
	case WPA_ALG_CCMP:
	case WPA_ALG_BIP_CMAC_128:
		wsec_key.algo = htod32(CRYPTO_ALGO_AES_CCM);
		val = 4;
		break;
	default:
		LOG_ERR("%s: Unknown algorithm %d", __func__, alg);
		ret = -EAGAIN;
		return ret;
	}

	if ((key_flag != KEY_FLAG_GROUP_RX) && (key_flag != KEY_FLAG_PAIRWISE_RX_TX)) {
		wsec_key.algo = htod32(CRYPTO_ALGO_OFF);
	}
	swap_key_from_host(&wsec_key);
	k_sleep(K_MSEC(10));
	ret = whd_wifi_set_iovar_buffer(airoc_sta_if, "wsec_key", &wsec_key, sizeof(wsec_key));
	if (ret != WHD_SUCCESS) {
		LOG_ERR("wsec_key fail ret = %d\n", ret);
		return ret;
	}

exit:
	if ((key_flag != KEY_FLAG_GROUP_RX) && (key_flag != KEY_FLAG_PAIRWISE_RX_TX)) {
		return ret;
	}

	ret = whd_wifi_get_iovar_value(airoc_sta_if, "wsec", &wsec);
	if (ret != WHD_SUCCESS) {
		LOG_ERR("get wsec error ret = %d", ret);
		return ret;
	}

	wsec |= val;
	ret = whd_wifi_set_iovar_value(airoc_sta_if, "wsec", wsec);
	if (ret != WHD_SUCCESS) {
		LOG_ERR("set wsec error ret = %d", ret);
		ret = -EAGAIN;
	}

	if (whd_driver->chip_info.fwcap_flags & (1 << WHD_FWCAP_GCMP)) {
		if (sec->pairwise_suite == WPA_CIPHER_GCMP) {
			algos = KEY_ALGO_MASK(CRYPTO_ALGO_AES_GCM256);
			mask = algos | KEY_ALGO_MASK(CRYPTO_ALGO_AES_CCM);
		}
		ret = whd_set_wsec_info_algos(airoc_sta_if, algos, mask);
	}
	if (ret == WHD_SUCCESS) {
		if (key_flag == KEY_FLAG_GROUP_RX) {
			ret = whd_wifi_set_ioctl_buffer(airoc_sta_if, WLC_SCB_AUTHORIZE,
							(uint8_t *)data->bssid, ETH_ALEN);
			if (ret != WHD_SUCCESS) {
				LOG_ERR("Failed to set SCB AUTHORIZE\n");
			}
			LOG_DBG("WLC_SCB_AUTHORIZE done");
		}
	} else {
		LOG_ERR("Failed to set wsec_info");
	}
	return ret;
}

static int wpa_auth_val(struct airoc_wifi_data *data, unsigned int *wpa_versions,
			unsigned int key_mgmt_suite, enum wps_mode wps)
{
	int val;
	/* Add WPA3 if needed */
	if ((*wpa_versions & WPA_PROTO_RSN) && (key_mgmt_suite & WPA_KEY_MGMT_SAE)) {
		*wpa_versions &= ~WPA_PROTO_RSN; /* Mark WPA3 use */
		*wpa_versions |= WPA_PROTO_WPA3; /* Mark WPA3 use */
	}
	val = 0;
	if (*wpa_versions & WPA_PROTO_WPA) { /* WPA */
		if (wpa_key_mgmt_wpa_psk(key_mgmt_suite)) {
			val |= WPA_AUTH_PSK;
		}
		if (wpa_key_mgmt_wpa_ieee8021x(key_mgmt_suite)) {
			val |= WPA_AUTH_UNSPECIFIED;
		}
	} else if (*wpa_versions & WPA_PROTO_RSN) { /* WPA2 */
		if (wpa_key_mgmt_wpa_psk(key_mgmt_suite)) {
			val |= WPA2_AUTH_PSK;
		}
		if (wpa_key_mgmt_wpa_ieee8021x(key_mgmt_suite)) {
			val |= WPA2_AUTH_UNSPECIFIED;
		}
	} else if (*wpa_versions & WPA_PROTO_WPA3) { /* WPA3 */
		val = WPA3_AUTH_SAE_PSK;
	} else {
		val = WPA_AUTH_DISABLED;
	}

	return val;
}

static int wpa_auth(struct airoc_wifi_data *data, unsigned int wpa_versions,
		    unsigned int key_mgmt_suite, enum wps_mode wps)
{
	int val;
	int ret = WHD_SUCCESS;
	struct whd_wpa_assoc_security *sec = &(data->assoc_sec);

	val = wpa_auth_val(data, &wpa_versions, key_mgmt_suite, wps);
	LOG_DBG("wpa auth val 0x%x", val);
	ret = whd_wifi_set_iovar_value(airoc_sta_if, "wpa_auth", val);
	if (ret != WHD_SUCCESS) {
		LOG_ERR("Failed to set wpa auth: %d ret: %d", val, ret);
		return ret;
	}

	sec->wpa_version = wpa_versions;

	return ret;
}

static int auth_type(struct airoc_wifi_data *data, int auth_alg)
{
	int type = -1;
	struct whd_wpa_assoc_security *sec = &(data->assoc_sec);
	int ret = WHD_SUCCESS;

	if (auth_alg & WPA_AUTH_ALG_OPEN) {
		type = WL_AUTH_OPEN_SYSTEM;
	}
	if (auth_alg & WPA_AUTH_ALG_SHARED) {
		type = WL_AUTH_SHARED_KEY;
	}
	if (auth_alg & WPA_AUTH_ALG_SAE) {
		type = WL_AUTH_SAE;
	}

	if (type == -1) {
		LOG_ERR("Unsupported ath alg = %d", auth_alg);
		return -1;
	}
	LOG_DBG("\nwpa auth type: auth 0x%x\n", type);
	ret = whd_wifi_set_iovar_value(airoc_sta_if, "auth", type);
	if (ret != WHD_SUCCESS) {
		LOG_ERR("Failed to set auth: %d ret: %d", type, ret);
		return ret;
	}

	sec->auth_alg = auth_alg;

	return ret;
}

static int set_cipher(struct airoc_wifi_data *data, unsigned int pairwise_suite,
		      unsigned int group_suite, enum wps_mode wps, bool isAp,
		      enum mfp_options mgmt_frame_protection, unsigned int key_mgmt_suite)
{
	int ret = WHD_SUCCESS;
	uint32_t pval = 0;
	uint32_t gval = 0;
	uint32_t wsec_val = 0;
	uint32_t mfp = 0;

	struct whd_wpa_assoc_security *sec = &(data->assoc_sec);

	switch (pairwise_suite) {
	case WPA_CIPHER_WEP104:
	case WPA_CIPHER_WEP40:
		pval = WEP_ENABLED;
		break;
	case WPA_CIPHER_TKIP:
		pval = TKIP_ENABLED;
		break;
	case WPA_CIPHER_CCMP:
	case WPA_CIPHER_AES_128_CMAC:
		pval = AES_ENABLED;
		break;
	case WPA_CIPHER_NONE:
		pval = 0;
		break;
	default:
		LOG_ERR("invalid cipher pairwise (%d)", pairwise_suite);
		return -EINVAL;
	}

	if (group_suite) {
		switch (group_suite) {
		case WPA_CIPHER_WEP104:
		case WPA_CIPHER_WEP40:
			gval = WEP_ENABLED;
			break;
		case WPA_CIPHER_TKIP:
			gval = TKIP_ENABLED;
			break;
		case WPA_CIPHER_CCMP:
		case WPA_CIPHER_AES_128_CMAC:
			gval = AES_ENABLED;
			break;
		case WPA_CIPHER_NONE:
			gval = 0;
			break;
		default:
			LOG_ERR("invalid cipher group (%d)", group_suite);
			return -EINVAL;
		}
	}

	wsec_val |= pval | gval;

	if (pval == AES_ENABLED && mgmt_frame_protection != NO_MGMT_FRAME_PROTECTION && !isAp) {
		ret = whd_wifi_get_iovar_value(airoc_sta_if, "mfp", &mfp);
		if (ret != WHD_SUCCESS) {
			LOG_ERR("Get MFP failed : err = %d", ret);
			return ret;
		}

		if (key_mgmt_suite == WPA_KEY_MGMT_PSK_SHA256 ||
		    key_mgmt_suite == WPA_KEY_MGMT_IEEE8021X_SHA256) {
			wsec_val |= MFP_SHA256;
		}

		wsec_val |= MFP_CAPABLE;

		if (mgmt_frame_protection == MGMT_FRAME_PROTECTION_REQUIRED) {
			wsec_val |= MFP_REQUIRED;
		}
	}
	LOG_DBG("setting cipher wsec 0x%x", wsec_val);
	ret = whd_wifi_set_iovar_value(airoc_sta_if, "wsec", wsec_val);
	if (ret != WHD_SUCCESS) {
		LOG_ERR("Failed to set wsec: %d ret: %d", wsec_val, ret);
		return ret;
	}

	sec->pairwise_suite = pairwise_suite;
	sec->group_suite = group_suite;

	return ret;
}

static int set_key_mgmt(struct airoc_wifi_data *data, unsigned int key_mgmt_suite,
			int req_handshake_offload)
{
	uint32_t val = 0;
	int ret = WHD_SUCCESS;
	struct whd_wpa_assoc_security *sec = &(data->assoc_sec);

	if (key_mgmt_suite) {
		ret = whd_wifi_get_iovar_value(airoc_sta_if, "wpa_auth", &val);
		if (ret != WHD_SUCCESS) {
			LOG_ERR("could not get wpa_auth (%d)", ret);
			return ret;
		}
		if (val & (WPA_AUTH_PSK | WPA_AUTH_UNSPECIFIED)) {
			switch (key_mgmt_suite) {
			case WPA_KEY_MGMT_IEEE8021X:
				val = WPA_AUTH_UNSPECIFIED;
				break;
			case WPA_KEY_MGMT_PSK:
				val = WPA_AUTH_PSK;
				break;
			default:
				LOG_ERR("WPA invalid key_mgmt_suite (0x%x)", key_mgmt_suite);
				ret = -EINVAL;
				return ret;
			}
		} else if (val & (WPA2_AUTH_PSK | WPA2_AUTH_UNSPECIFIED)) {
			switch (key_mgmt_suite) {
			case WPA_KEY_MGMT_IEEE8021X:
				val = WPA2_AUTH_UNSPECIFIED;
				break;
			case WPA_KEY_MGMT_IEEE8021X_SHA256:
				val = WPA2_AUTH_1X_SHA256;
				break;
			case WPA_KEY_MGMT_PSK_SHA256:
				val = WPA2_AUTH_PSK_SHA256;
				break;
			case WPA_KEY_MGMT_PSK:
				val = WPA2_AUTH_PSK;
				break;
			default:
				LOG_ERR("WPA2 invalid key_mgmt_suite (0x%x)", key_mgmt_suite);
				ret = -EINVAL;
				return ret;
			}
		} else if (val & WPA3_AUTH_SAE_PSK) {
			switch (key_mgmt_suite) {
			case WPA_KEY_MGMT_IEEE8021X:
				val = WPA3_AUTH_1X_SUITE_B_SHA384;
				break;
			case WPA_KEY_MGMT_IEEE8021X_SHA256:
				val = WPA3_AUTH_1X_SHA256;
				break;
			case WPA_KEY_MGMT_SAE:
				val = WPA3_AUTH_SAE_PSK;
				break;
			default:
				LOG_ERR("WPA3 invalid key_mgmt_suite (0x%x)", key_mgmt_suite);
				ret = -EINVAL;
				return ret;
			}
		} else {
			LOG_ERR("Unhandled wpa_auth, can't proceed");
			ret = -EINVAL;
			return ret;
		}
		LOG_DBG("setting key_mgmt wpa_auth 0x%x", val);
		ret = whd_wifi_set_iovar_value(airoc_sta_if, "wpa_auth", val);
		if (ret != WHD_SUCCESS) {
			LOG_ERR("Could not set wpa_auth (0x%x)", ret);
			return ret;
		}
	}

	sec->key_mgmt_suite = key_mgmt_suite;

	return ret;
}

static int set_mfp(struct airoc_wifi_data *data, enum mfp_options mgmt_frame_protection)
{
	uint32_t mfp = WL_MFP_NONE;
	uint32_t current_mfp = WL_MFP_NONE;
	bool fw_support = false;
	int ret = WHD_SUCCESS;

	ret = whd_wifi_get_iovar_value(airoc_sta_if, "mfp", &current_mfp);
	if (ret == WHD_SUCCESS) {
		fw_support = true;
	}

	if (mgmt_frame_protection == MGMT_FRAME_PROTECTION_REQUIRED) {
		mfp = WL_MFP_REQUIRED;
	} else if (mgmt_frame_protection == MGMT_FRAME_PROTECTION_OPTIONAL) {
		mfp = WL_MFP_CAPABLE;
	} else {
		if (fw_support) {
			if (current_mfp != mfp) {
				LOG_DBG("setting mfp 0x%x", mfp);
				ret = whd_wifi_set_iovar_value(airoc_sta_if, "mfp", mfp);
				if (ret != WHD_SUCCESS) {
					LOG_ERR("Failed to set mfp: %d ret: %d", mfp, ret);
					return ret;
				}
			}
		}
	}

	if (mfp && !fw_support) {
		LOG_ERR("MFP capability found in mgmt_frame_protection. But fw doesn't seem to "
			"support MFP");
		return -EINVAL;
	}

	return ret;
}

static int whd_connect(struct airoc_wifi_data *data, struct wpa_driver_associate_params *params)
{
	int ret = WHD_SUCCESS;
	struct whd_wpa_assoc_security *sec = &(data->assoc_sec);
	wlc_ssid_t *ssid_params = NULL;
	uint32_t algos = 0, mask = 0;
	whd_driver_t whd_driver = airoc_sta_if->whd_driver;

	if (params->ssid == NULL) {
		LOG_ERR("%s: No SSID", __func__);
		return -EAGAIN;
	}

	if (data->is_sta_connected) {
		if (!memcmp(data->ssid.value, params->ssid, params->ssid_len)) {
			LOG_ERR("Already connected to the same AP");
		} else {
			LOG_ERR("Already connected to some AP");
			ret = whd_wifi_set_ioctl_buffer(airoc_sta_if, WLC_DISASSOC, NULL, 0);
			if (ret != WHD_SUCCESS) {
				LOG_ERR("\nDisassoc fail ret = %d", ret);
				return ret;
			}
			data->is_sta_connected = WHD_FALSE;
		}
	}

	if (data->is_sta_connected) {
		return ret;
	}

	memcpy(data->ssid.value, params->ssid, params->ssid_len);
	data->ssid.length = params->ssid_len;

	ret = wpa_auth(data, params->wpa_proto, params->key_mgmt_suite, params->wps);
	if (ret != WHD_SUCCESS) {
		LOG_ERR("set wpa_auth error ret = %d", ret);
		return ret;
	}

	ret = auth_type(data, params->auth_alg);
	if (ret != WHD_SUCCESS) {
		LOG_ERR("set auth error ret = %d", ret);
		return ret;
	}

	ret = set_cipher(data, params->pairwise_suite, params->group_suite, params->wps, false,
			 params->mgmt_frame_protection, params->key_mgmt_suite);
	if (ret != WHD_SUCCESS) {
		LOG_ERR("set cipher error ret = %d", ret);
		return ret;
	}

	if (whd_driver->chip_info.fwcap_flags & (1 << WHD_FWCAP_GCMP)) {
		if (sec->pairwise_suite == WPA_CIPHER_GCMP) {
			algos = KEY_ALGO_MASK(CRYPTO_ALGO_AES_GCM256);
			mask = algos | KEY_ALGO_MASK(CRYPTO_ALGO_AES_CCM);
		}
		ret = whd_set_wsec_info_algos(airoc_sta_if, algos, mask);
		if (ret != WHD_SUCCESS) {
			LOG_ERR("Failed to wsec_info");
		}
	}

	ret = set_mfp(data, params->mgmt_frame_protection);
	if (ret != WHD_SUCCESS) {
		LOG_ERR("MFP set failed err:%d", ret);
		return ret;
	}

	ret = set_key_mgmt(data, params->key_mgmt_suite, params->req_handshake_offload);
	if (ret != WHD_SUCCESS) {
		LOG_ERR("Invalid key mgmt");
		return ret;
	}

	ssid_params = (wlc_ssid_t *)whd_mem_malloc(sizeof(wlc_ssid_t));
	if (ssid_params == NULL) {
		LOG_ERR("%s: allocation failed, size=%zu", __func__, sizeof(wlc_ssid_t));
		return WHD_MALLOC_FAILURE;
	}

	whd_mem_memset(ssid_params, 0, sizeof(wlc_ssid_t));
	ssid_params->SSID_len = data->ssid.length;
	whd_mem_memcpy(ssid_params->SSID, data->ssid.value, ssid_params->SSID_len);
	data->key_mgmt_suite = params->key_mgmt_suite;

	ret = whd_wifi_set_ioctl_buffer(airoc_sta_if, WLC_SET_SSID, ssid_params,
					sizeof(wlc_ssid_t));
	if (ret != WHD_SUCCESS) {
		LOG_ERR("Failed to trigger join ret: %d", ret);
	}

	whd_mem_free(ssid_params);
	return ret;
}

int airoc_wifi_wpa_supp_associate(void *priv, struct wpa_driver_associate_params *params)
{
	int ret = WHD_SUCCESS;
	uint32_t infra;
	struct airoc_wifi_data *data = (struct airoc_wifi_data *)priv;
	struct zep_drv_if_ctx *if_ctx = data->supp_if_ctx;
	uint32_t pm = (uint32_t)PM_OFF;

	ret = whd_wifi_set_ioctl_value(airoc_sta_if, WLC_SET_PM, pm);
	if (ret != WHD_SUCCESS) {
		LOG_ERR("Failed to set PM to %d\n", pm);
	}

	if (params->mode == IEEE80211_MODE_IBSS || params->mode == IEEE80211_MODE_INFRA) {
		if (params->bssid) {
			whd_mem_memcpy(data->bssid, params->bssid, ETH_ALEN);
		}
		if (params->mode == IEEE80211_MODE_INFRA) {
			infra = 1;
			/* P2P to be handled here */
			/* WPS to be handled here */
		} else {
			infra = 0;
		}
		data->mode = params->mode;
		/* set infrastructure mode */
		infra = htod32(infra);
		ret = whd_wifi_set_ioctl_buffer(airoc_sta_if, WLC_SET_INFRA, &infra, sizeof(int));
		if (ret != WHD_SUCCESS) {
			LOG_ERR("Failed to set infra: %d ret: %d", infra, ret);
			goto exit;
		}
		memcpy(if_ctx->ssid, params->ssid, params->ssid_len);
		if_ctx->ssid_len = params->ssid_len;
		data->assoc_channel = wifi_utils_freq_to_chan(params->freq.freq);
		ret = whd_connect(data, params);
	}

exit:
	if (ret != WHD_SUCCESS) {
		whd_mem_memset(data->bssid, 0, ETH_ALEN);
		LOG_ERR("whd_connect() failed, ret: %d", ret);
	}
	return ret;
}

int airoc_wifi_wpa_supp_authenticate(void *if_priv, struct wpa_driver_auth_params *params,
				     struct wpa_bss *curr_bss)
{
	/* Nothing to do here, everything will be handled in the associate op */
	return WHD_SUCCESS;
}

int airoc_wifi_wpa_supp_set_supp_port(void *if_priv, int authorized, char *bssid)
{
	return WHD_SUCCESS;
}

int airoc_wifi_wpa_supp_deauthenticate(void *if_priv, const char *addr, unsigned short reason_code)
{
	int ret = WHD_SUCCESS;
	struct airoc_wifi_data *data = (struct airoc_wifi_data *)if_priv;
	scb_val_t scb_val;

	os_memcpy(scb_val.ea.octet, addr, ETH_ALEN);
	scb_val.val = htod32(reason_code);

	ret = whd_wifi_set_ioctl_buffer(airoc_sta_if, WLC_DISASSOC, (void *)&scb_val,
					sizeof(scb_val_t));
	if (ret != WHD_SUCCESS) {
		LOG_ERR("Dissasoc failed, ret: %d\n", ret);
	}

	ret = whd_wifi_set_ioctl_buffer(airoc_sta_if, WLC_SCB_DEAUTHENTICATE_FOR_REASON,
					(void *)&scb_val, sizeof(scb_val_t));
	if (ret != WHD_SUCCESS) {
		LOG_ERR("Deauth failed, ret: %d\n", ret);
	}
	data->is_sta_connected = false;

	return ret;
}

int airoc_wifi_wpa_supp_send_mlme(void *if_priv, const u8 *data, size_t data_len, int noack,
				  unsigned int freq, int no_cck, int offchanok,
				  unsigned int wait_time, int cookie)
{
	const struct device *dev = net_if_get_device(airoc_wifi_iface);
	struct airoc_wifi_data *airoc_data = dev->data;
	int ret = WHD_SUCCESS;
	const struct ieee80211_mgmt *mgmt;
	uint32_t auth_params_len = 0;
	uint32_t channel = wifi_utils_freq_to_chan(freq);
	whd_auth_params_t *auth_params;

	if (data == NULL || data_len == 0) {
		LOG_ERR("send_mlme: data/data_len is NULL");
		return WHD_BADARG;
	}

	if (channel == 0U) {
		channel = airoc_data->assoc_channel;
	}
	if (channel == 0U && whd_wifi_get_channel(airoc_sta_if, &channel) != WHD_SUCCESS) {
		return WHD_BADARG;
	}

	mgmt = (const struct ieee80211_mgmt *)data;
	auth_params_len = offsetof(whd_auth_params_t, data) + data_len;
	auth_params = (whd_auth_params_t *)whd_mem_malloc(auth_params_len);
	if (auth_params == NULL) {
		LOG_ERR("%s: allocation failed, size=%u", __func__, auth_params_len);
		return WHD_MALLOC_FAILURE;
	}

	auth_params->len = data_len + DOT11_MGMT_HDR_LEN;
	auth_params->fc = mgmt->frame_control;
	auth_params->dwell_time = MGMT_AUTH_FRAME_DWELL_TIME;
	auth_params->channel = channel;

	memcpy(auth_params->da.octet, &mgmt->da[0], ETHER_ADDR_LEN);
	memcpy(auth_params->bssid.octet, &mgmt->bssid[0], ETHER_ADDR_LEN);

	auth_params->packetId = htod32(cookie);
	memcpy(auth_params->data, data, data_len);

	memcpy(airoc_data->mgmt_tx_data, data, data_len);
	airoc_data->mgmt_tx_data_len = data_len;

	ret = whd_wifi_send_auth_frame(airoc_sta_if, auth_params);

	if (auth_params) {
		whd_mem_free(auth_params);
	}

	return ret;
}

int airoc_wifi_wpa_supp_send_ext_auth_sts(void *if_priv, struct external_auth *params)
{
	whd_buffer_t buffer;
	whd_auth_req_status_t *auth_status;

	if (params == NULL) {
		LOG_ERR("Invalid param in func %s at line %d", __func__, __LINE__);
		return WHD_WLAN_BADARG;
	}

	auth_status = (whd_auth_req_status_t *)whd_cdc_get_iovar_buffer(
		airoc_sta_if->whd_driver, &buffer, sizeof(whd_auth_req_status_t),
		IOVAR_STR_AUTH_STATUS);

	CHECK_IOCTL_BUFFER(auth_status);

	auth_status->ssid_len = params->ssid_len;

	whd_mem_memcpy(auth_status->ssid, params->ssid, auth_status->ssid_len);
	whd_mem_memcpy(auth_status->peer_mac.octet, params->bssid, 6);

	if (params->status == DOT11_SC_SUCCESS) {
		auth_status->flags = WL_EXTAUTH_SUCCESS;
	} else {
		auth_status->flags = WL_EXTAUTH_FAIL;
	}

	RETURN_WITH_ASSERT(whd_cdc_send_iovar(airoc_sta_if, CDC_SET, buffer, NULL));

	return 0;
}
#endif

#if defined(CONFIG_IFX_WIFI_SOFTAP_SUPPORT)
int airoc_wifi_wpa_supp_init_ap(void *if_priv, struct wpa_driver_associate_params *params)
{
	struct airoc_wifi_data *data = NULL;
	struct zep_drv_if_ctx *if_ctx = NULL;
	int ret = -1;

	if (!if_priv || !params) {
		LOG_ERR("%s: Invalid params", __func__);
		return ret;
	}
	if (params->mode != IEEE80211_MODE_AP) {
		LOG_ERR("%s: Invalid mode", __func__);
		return ret;
	}

	data = (struct airoc_wifi_data *)if_priv;
	if_ctx = data->supp_if_ctx;

	if (k_sem_take(&data->sema_common, K_MSEC(AIROC_WIFI_WAIT_SEMA_MS)) != 0) {
		return -EAGAIN;
	}

	if (data->is_sta_connected) {
		ret = -EBUSY;
		goto out;
	}

	if (data->is_ap_up) {
		ret = -EAGAIN;
		goto out;
	}

	if (!data->second_interface_init) {
		if (whd_add_secondary_interface(data->whd_drv, NULL, &airoc_ap_if) !=
		    CY_RSLT_SUCCESS) {
			ret = -EAGAIN;
			goto out;
		}
		data->second_interface_init = true;
	}
	ret = 0;
out:
	k_sem_give(&data->sema_common);

	return ret;
}

int airoc_wifi_wpa_supp_start_ap(void *if_priv, struct wpa_driver_ap_params *params)
{
	struct airoc_wifi_data *data = NULL;
	struct zep_drv_if_ctx *if_ctx = NULL;
	whd_security_t security = WHD_SECURITY_OPEN;
	whd_ssid_t ssid;
	uint8_t channel = 1;
	int ret = -1;

	if (!if_priv || !params) {
		LOG_ERR("%s: Invalid params", __func__);
		return ret;
	}
	data = (struct airoc_wifi_data *)if_priv;
	if_ctx = data->supp_if_ctx;

	if (!if_ctx) {
		LOG_ERR("%s: if_ctx is NULL", __func__);
		return ret;
	}

	if (!data->second_interface_init) {
		LOG_ERR("second_interface_init is down");
		return ret;
	}

	if (k_sem_take(&data->sema_common, K_MSEC(AIROC_WIFI_WAIT_SEMA_MS)) != 0) {
		return -EAGAIN;
	}

	ssid.length = params->ssid_len;
	memcpy(ssid.value, params->ssid, ssid.length);

	/* make sure to set valid channels for 2G and 5G:
	 * - 2G channels from 1 to 11,
	 * - 5G channels from 36 to 165
	 */
	if (params->freq) {
		if (((params->freq->channel > 0) && (params->freq->channel < 12)) ||
		    ((params->freq->channel > 35) && (params->freq->channel < 166))) {
			channel = params->freq->channel;
		} else {
			channel = 1;
			LOG_ERR("Discard of setting unsupported channel: %u (will set 1)",
				params->freq->channel);
		}
	}

	if (params->privacy == 0) {
		security = WHD_SECURITY_OPEN;
	} else if (params->wpa_version & WPA_PROTO_WPA3) {
		security = WHD_SECURITY_WPA3_SAE;
	} else if (params->wpa_version & WPA_PROTO_RSN) {
		security = WHD_SECURITY_WPA2_AES_PSK;
	} else if (params->wpa_version & WPA_PROTO_WPA) {
		security = WHD_SECURITY_WPA_AES_PSK;
	} else {
		LOG_ERR("Unknown security param, can't start_ap\n");
		return -1;
	}

	/* Use PSK for WPA2 */
	const uint8_t *key_data = NULL;
	size_t key_len = 0;

	if (security != WHD_SECURITY_OPEN) {
		if (params->psk_len >= 8 && params->psk_len <= 64) {
			key_data = params->psk;
			key_len = params->psk_len;

			if (params->psk_len == 32) {
				LOG_DBG("Using binary PSK, len=%d", key_len);
			} else {
				LOG_DBG("Using ASCII passphrase, len=%d", key_len);
			}
		} else {
			LOG_ERR("No valid PSK provided: psk=%p (len=%d)", params->psk,
				params->psk_len);
			ret = -EINVAL;
			goto out;
		}
	}

	if (whd_wifi_init_ap(airoc_ap_if, &ssid, security, key_data, key_len, channel) != 0) {
		LOG_ERR("Failed to init whd ap interface");
		ret = -EAGAIN;
		goto out;
	}

	if (whd_wifi_start_ap(airoc_ap_if) != 0) {
		LOG_ERR("Failed to start whd ap interface");
		ret = -EAGAIN;
		goto out;
	}

	/* set event handler */
	if (whd_management_set_event_handler(airoc_ap_if, ap_link_events,
					     airoc_wifi_ap_link_events_handler, NULL,
					     &ap_event_handler_index) != 0) {
		whd_wifi_stop_ap(airoc_ap_if);
		ret = -EAGAIN;
		goto out;
	}

	data->is_ap_up = true;
	airoc_if = airoc_ap_if;
	net_if_dormant_off(data->iface);

	ret = 0;
out:
	k_sem_give(&data->sema_common);
	return ret;
}

int airoc_wifi_wpa_supp_reg_mgmt_frame(void *if_priv, u16 frame_type, size_t match_len,
				       const u8 *match)
{
	if (!if_priv || (match_len && !match)) {
		LOG_ERR("%s: Invalid params", __func__);
		return 1;
	}
	return 0;
}
#endif

#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT)
static void airoc_build_band_5g_min(struct wpa_supp_event_supported_band *band)
{
	static const uint8_t chs[] = {36, 40, 44, 48, 149, 153, 157, 161, 165};
	static const unsigned short br[] = {60, 90, 120, 180, 240, 360, 480, 540};

	memset(band, 0, sizeof(*band));
	band->band = 1; /* 5GHz */
	band->wpa_supp_n_channels = (unsigned short)(ARRAY_SIZE(chs));
	band->wpa_supp_n_bitrates = (unsigned short)(ARRAY_SIZE(br));

	for (int i = 0; i < band->wpa_supp_n_channels; i++) {
		band->channels[i].ch_valid = 1;
		band->channels[i].center_frequency =
			wifi_utils_chan_to_freq(WIFI_FREQ_BAND_5_GHZ, chs[i]);
		band->channels[i].wpa_supp_flags = 0;
		band->channels[i].wpa_supp_max_power = 20;
		band->channels[i].dfs_state = 0;
	}

	for (int i = 0; i < band->wpa_supp_n_bitrates; i++) {
		band->bitrates[i].wpa_supp_bitrate = br[i];
		band->bitrates[i].wpa_supp_flags = 0;
	}
}

static void airoc_build_band_2g_min(struct wpa_supp_event_supported_band *band)
{
	static const unsigned short br[] = {10, 20, 55, 110, 60, 90, 120, 180, 240, 360, 480, 540};

	memset(band, 0, sizeof(*band));
	band->band = 0;                 /* 2.4GHz */
	band->wpa_supp_n_channels = 11; /* ch1..11 */
	band->wpa_supp_n_bitrates = (unsigned short)(ARRAY_SIZE(br));

	for (int i = 0; i < band->wpa_supp_n_channels; i++) {
		int ch = i + 1; /* 1..11 */

		band->channels[i].ch_valid = 1;
		band->channels[i].center_frequency =
			wifi_utils_chan_to_freq(WIFI_FREQ_BAND_2_4_GHZ, (uint8_t)ch);
		band->channels[i].wpa_supp_flags = 0;
		band->channels[i].wpa_supp_max_power = 20;
		band->channels[i].dfs_state = 0;
	}

	for (int i = 0; i < band->wpa_supp_n_bitrates; i++) {
		band->bitrates[i].wpa_supp_bitrate = br[i];
		band->bitrates[i].wpa_supp_flags = 0;
	}
}

static int airoc_emit_minimal_wiphy(void *if_priv)
{
	struct airoc_wifi_data *data = NULL;
	struct wpa_supp_event_supported_band band2g;
	struct wpa_supp_event_supported_band band5g;

	airoc_build_band_2g_min(&band2g);
	airoc_build_band_5g_min(&band5g);
	data = (struct airoc_wifi_data *)if_priv;

	data->airoc_wifi_wpa_supp_dev_callbk_fns.get_wiphy_res(data->supp_if_ctx, &band2g);
	data->airoc_wifi_wpa_supp_dev_callbk_fns.get_wiphy_res(data->supp_if_ctx, &band5g);
	data->airoc_wifi_wpa_supp_dev_callbk_fns.get_wiphy_res(data->supp_if_ctx, NULL);
	return 0;
}

int airoc_wifi_wpa_supp_get_wiphy(void *if_priv)
{
	int status = -EAGAIN;
	struct airoc_wifi_data *data = NULL;

	if (!if_priv) {
		LOG_ERR("%s: Missing interface context", __func__);
		goto out;
	}

	data = (struct airoc_wifi_data *)if_priv;
	status = airoc_emit_minimal_wiphy(if_priv);
out:
	return status;
}

static const struct zep_wpa_supp_dev_ops airoc_wifi_wpa_drv_ops = {
	.init = airoc_wifi_wpa_supp_dev_init,
	.scan2 = airoc_wifi_wpa_supp_scan2,
	.scan_abort = airoc_wifi_wpa_supp_scan_abort,
	.get_scan_results2 = airoc_wifi_wpa_supp_get_scan_results2,
	.set_key = airoc_wifi_wpa_supp_set_key,
	.get_capa = airoc_wifi_wpa_supp_get_capa,
	.get_conn_info = airoc_wifi_wpa_supp_get_conn_info,
	.get_wiphy = airoc_wifi_wpa_supp_get_wiphy,
	.authenticate = airoc_wifi_wpa_supp_authenticate,
	.associate = airoc_wifi_wpa_supp_associate,
	.set_supp_port = airoc_wifi_wpa_supp_set_supp_port,
	.signal_poll = airoc_wifi_wpa_supp_signal_poll,
	.send_mlme = airoc_wifi_wpa_supp_send_mlme,
	.send_external_auth_status = airoc_wifi_wpa_supp_send_ext_auth_sts,
	.deauthenticate = airoc_wifi_wpa_supp_deauthenticate,
#if defined(CONFIG_IFX_WIFI_SOFTAP_SUPPORT)
	.init_ap = airoc_wifi_wpa_supp_init_ap,
	.start_ap = airoc_wifi_wpa_supp_start_ap,
	.register_mgmt_frame = airoc_wifi_wpa_supp_reg_mgmt_frame,
#endif
};
#endif

static int airoc_set_power_save(const struct device *dev, struct net_if *iface,
				struct wifi_ps_params *params)
{
	struct airoc_wifi_data *data = dev->data;
	whd_result_t ret;

	if (airoc_sta_if == NULL) {
		return -ENODEV;
	}

	if (iface != data->iface || data->is_ap_up || params->type != WIFI_PS_PARAM_STATE) {
		params->fail_reason = WIFI_PS_PARAM_FAIL_OPERATION_NOT_SUPPORTED;
		return -ENOTSUP;
	}

	switch (params->enabled) {
	case WIFI_PS_ENABLED:
		/* Use WHD's default 200 ms PM2 policy, matching Linux PM_FAST. */
		ret = whd_wifi_enable_powersave_with_throughput(airoc_sta_if, 200U);
		break;
	case WIFI_PS_DISABLED:
		ret = whd_wifi_disable_powersave(airoc_sta_if);
		break;
	default:
		params->fail_reason = WIFI_PS_PARAM_FAIL_UNSPECIFIED;
		return -EINVAL;
	}

	if (ret != WHD_SUCCESS) {
		params->fail_reason = WIFI_PS_PARAM_FAIL_CMD_EXEC_FAIL;
		LOG_ERR("Failed to set power save: %u", ret);
		return -EIO;
	}

	return 0;
}

static int airoc_get_power_save_config(const struct device *dev, struct net_if *iface,
				       struct wifi_ps_config *config)
{
	struct airoc_wifi_data *data = dev->data;
	uint32_t mode;
	uint32_t timeout_ms = 0U;
	whd_result_t ret;

	if (airoc_sta_if == NULL) {
		return -ENODEV;
	}

	if (iface != data->iface || data->is_ap_up) {
		return -ENOTSUP;
	}

	ret = whd_wifi_get_powersave_mode(airoc_sta_if, &mode);
	if (ret != WHD_SUCCESS) {
		LOG_ERR("Failed to get power save: %u", ret);
		return -EIO;
	}

	/* PM2 return-to-sleep policy and WMM-PS are separate settings. */
	if (mode != NO_POWERSAVE_MODE && mode != PM1_POWERSAVE_MODE && mode != PM2_POWERSAVE_MODE) {
		return -ENOTSUP;
	}

	if (mode == PM2_POWERSAVE_MODE) {
		ret = whd_wifi_get_iovar_value(airoc_sta_if, IOVAR_STR_PM2_SLEEP_RET, &timeout_ms);
		if (ret != WHD_SUCCESS) {
			LOG_ERR("Failed to get power save timeout: %u", ret);
			return -EIO;
		}
	}

	memset(config, 0, sizeof(*config));
	config->ps_params.enabled = mode == NO_POWERSAVE_MODE ? WIFI_PS_DISABLED : WIFI_PS_ENABLED;
	config->ps_params.mode = WIFI_PS_MODE_LEGACY;
	config->ps_params.timeout_ms = timeout_ms;
	config->ps_params.wakeup_mode = WIFI_PS_WAKEUP_MODE_DTIM;
	return 0;
}

static const struct wifi_mgmt_ops airoc_wifi_mgmt = {
	.scan = airoc_mgmt_scan,
	.connect = airoc_mgmt_connect,
	.disconnect = airoc_mgmt_disconnect,
	.ap_enable = airoc_mgmt_ap_enable,
	.ap_disable = airoc_mgmt_ap_disable,
	.iface_status = airoc_iface_status,
	.set_power_save = airoc_set_power_save,
	.get_power_save_config = airoc_get_power_save_config,
#if defined(CONFIG_NET_STATISTICS_WIFI)
	.get_stats = airoc_mgmt_wifi_stats,
#endif
};

static DEVICE_API(wifi_native, airoc_api) = {
	.wifi_iface.iface_api.init = airoc_mgmt_init,
	.wifi_iface.send = airoc_mgmt_send,
	.wifi_iface.get_capabilities = airoc_get_capabilities,
	.wifi_iface.set_config = airoc_set_config,
	.wifi_mgmt_api = &airoc_wifi_mgmt,
#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT)
	.wifi_drv_ops = &airoc_wifi_wpa_drv_ops,
#endif
};

#ifndef CONFIG_WIFI_NM_WPA_SUPPLICANT
NET_DEVICE_DT_INST_DEFINE(0, airoc_init, NULL, &airoc_wifi_data, &airoc_wifi_config,
			  CONFIG_WIFI_INIT_PRIORITY, &airoc_api, ETHERNET_L2,
			  NET_L2_GET_CTX_TYPE(ETHERNET_L2), NET_ETH_MTU);

CONNECTIVITY_WIFI_MGMT_BIND(Z_DEVICE_DT_DEV_ID(DT_DRV_INST(0)));
#else
NET_DEVICE_INIT_INSTANCE(airoc_wifi_sta, "wlan0", 0, airoc_init, NULL, &airoc_wifi_data,
			 &airoc_wifi_config, CONFIG_WIFI_INIT_PRIORITY, &airoc_api, ETHERNET_L2,
			 NET_L2_GET_CTX_TYPE(ETHERNET_L2), NET_ETH_MTU)

CONNECTIVITY_WIFI_MGMT_BIND(airoc_wifi_sta);
#endif

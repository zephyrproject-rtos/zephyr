/*
 * Copyright (c) 2020-2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT espressif_esp32_wifi

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(esp32_wifi, CONFIG_WIFI_LOG_LEVEL);

#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi_utils.h>
#if defined(CONFIG_NET_CONNECTION_MANAGER_CONNECTIVITY_WIFI_MGMT)
#include <zephyr/net/conn_mgr/connectivity_wifi_mgmt.h>
#endif
#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
#include <zephyr/net/wifi_nm.h>
#endif
#include <zephyr/device.h>
#include <zephyr/pm/device.h>
#include <zephyr/kernel.h>
#include <soc.h>
#include <esp_private/esp_clk.h>
#include <esp_private/sleep_modem.h>
#include <esp_private/wifi.h>
#include <esp_event.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <esp_wpa.h>
#if defined(CONFIG_ESP32_WIFI_ENTERPRISE)
#include <esp_eap_client.h>
#include <mbedtls/platform_util.h>
#endif
#if defined(CONFIG_ESP32_WIFI_RRM_SUPPORT)
#include <esp_rrm.h>
#endif
#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
#include <esp_wnm.h>
#endif
#include <esp_mac.h>
#include <wifi/wifi_event.h>

#if defined(CONFIG_WIFI_ESP32_MESH)
#include "esp_wifi_mesh_priv.h"
#endif

#if CONFIG_SOC_SERIES_ESP32S2 || CONFIG_SOC_SERIES_ESP32C3
#include <esp_private/adc_share_hw_ctrl.h>
#endif /* CONFIG_SOC_SERIES_ESP32S2 || CONFIG_SOC_SERIES_ESP32C3 */

/* use global iface pointer to support any ethernet driver */
/* necessary for wifi callback functions */
NET_IF_DT_INST_DECLARE(0, 0);
#define esp32_wifi_iface NET_IF_DT_INST_GET(0, 0)
static struct esp32_wifi_runtime esp32_data;

#if defined(CONFIG_ESP32_WIFI_STA_LINK_HOLD_MS) && CONFIG_ESP32_WIFI_STA_LINK_HOLD_MS > 0
#define ESP32_WIFI_LINK_HOLD
#endif

/*
 * Signalled by the WIFI_EVENT_STA_START handler. Station events run on the
 * event task, so a caller that starts the station and needs it running (the
 * connect path) waits on this instead of reading the state right after the
 * start call returns.
 */
static K_SEM_DEFINE(esp32_sta_started_sem, 0, 1);

#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
NET_IF_DT_INST_DECLARE(0, 1);
#define esp32_wifi_iface_ap NET_IF_DT_INST_GET(0, 1)
static struct esp32_wifi_runtime esp32_ap_sta_data;
#endif

enum esp32_state_flag {
	ESP32_STA_STOPPED,
	ESP32_STA_STARTED,
	ESP32_STA_CONNECTING,
	ESP32_STA_CONNECTED,
	ESP32_STA_ROAMING,
	ESP32_STA_DISCONNECTING,
	ESP32_AP_STARTED,
	ESP32_AP_CONNECTED,
	ESP32_AP_DISCONNECTED,
	ESP32_AP_STOPPED,
};

struct esp32_wifi_status {
	char ssid[WIFI_SSID_MAX_LEN + 1];
	char pass[WIFI_PSK_MAX_LEN + 1];
	wifi_auth_mode_t security;
	bool connected;
	uint8_t channel;
	int rssi;
};

struct esp32_wifi_runtime {
	uint8_t mac_addr[WIFI_MAC_ADDR_LEN];
	uint8_t frame_buf[NET_ETH_MAX_FRAME_SIZE];
#if defined(CONFIG_NET_STATISTICS_WIFI)
	struct net_stats_wifi stats;
#endif
	struct esp32_wifi_status status;
	scan_result_cb_t scan_cb;
	/* Interface the scan was requested on; results are reported through it. */
	struct net_if *scan_iface;
	uint8_t state;
	uint8_t ap_connection_cnt;
	uint8_t connect_failures;
	bool connect_no_ap;
	enum wifi_conn_status connect_abort_status;
	bool connect_in_backoff;
	bool connect_auto;
	bool connect_retry_short;
	uint8_t connect_reason;
	bool disconnect_requested;
	atomic_t connect_seq;
	struct k_work_delayable connect_retry_work;
	struct k_work_delayable connect_timeout_work;
	bool ap_config_busy;
	bool ap_running;
	struct k_mutex send_lock;
	struct k_sem tx_done_sem;
	/* Received frames dropped because no net_pkt/net_buf was free, since
	 * boot or the last Wi-Fi statistics reset
	 */
	uint32_t rx_nobuf_drops;
#if defined(CONFIG_ESP32_WIFI_ENTERPRISE)
	struct wifi_enterprise_creds_params enterprise_creds;
	bool enterprise_enabled;
	uint8_t *key_passwd;
	uint8_t key_passwd_len;
#endif
#if defined(CONFIG_ESP32_WIFI_RRM_SUPPORT)
	/* Only takes effect on the next connect; kept so cfg_11k can read back. */
	bool enable_11k;
#endif
#if defined(CONFIG_ESP32_WIFI_SIGNAL_CHANGE_EVENT)
	/* Currently armed threshold; the library's watch is one-shot. */
	int rssi_threshold;
	struct k_work_delayable rssi_recover_work;
#endif
#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
	struct k_work_delayable roam_timeout_work;
#endif
#if defined(ESP32_WIFI_LINK_HOLD)
	/* A lost link the application was not told about yet */
	struct k_work_delayable link_hold_work;
	bool link_held;
#endif
};

/*
 * Sized for every event the driver and the mesh stack handle, with a little
 * headroom: the largest of those payloads is 48 bytes (station connected). The
 * buffer is copied into every queue entry, so the cost is this size plus the
 * entry header times ESP32_WIFI_EVENT_QUEUE_SIZE; the BUILD_ASSERT below keeps
 * it honest if a handled event ever grows.
 *
 * Some library events carry far more than this (WPS enrollee credentials are
 * 289 bytes, a DPP configuration object runs to a few kilobytes), but none of
 * them are handled here and they are too large to copy inline into every queue
 * entry. Such an event is rejected by esp_event_post() rather than delivered
 * without its payload.
 */
#define ESP32_WIFI_EVENT_DATA_MAX 64

/* 2.4 GHz channel 14 is passive-only; 5 GHz channels 52-144 require DFS. */
#define ESP32_WIFI_CHAN_14     14
#define ESP32_WIFI_DFS_CHAN_LO 52
#define ESP32_WIFI_DFS_CHAN_HI 144

#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_WIFI_SUPPORT_5G)
/* Channel number for each bit of wifi_5g_channel_bit_t, which starts at BIT(1). */
static const uint8_t esp32_wifi_5g_chan[] = {
	36,  40,  44,  48,  52,  56,  60,  64,  100, 104, 108, 112, 116, 120,
	124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165, 169, 173, 177,
};
#endif

BUILD_ASSERT(sizeof(wifi_event_sta_connected_t) <= ESP32_WIFI_EVENT_DATA_MAX &&
		     sizeof(wifi_event_sta_disconnected_t) <= ESP32_WIFI_EVENT_DATA_MAX &&
		     sizeof(wifi_event_ap_staconnected_t) <= ESP32_WIFI_EVENT_DATA_MAX &&
		     sizeof(wifi_event_ap_stadisconnected_t) <= ESP32_WIFI_EVENT_DATA_MAX,
	     "ESP32_WIFI_EVENT_DATA_MAX is too small for a handled Wi-Fi event payload");

#if defined(CONFIG_ESP32_WIFI_SIGNAL_CHANGE_EVENT)
BUILD_ASSERT(sizeof(wifi_event_bss_rssi_low_t) <= ESP32_WIFI_EVENT_DATA_MAX,
	     "ESP32_WIFI_EVENT_DATA_MAX is too small for the low RSSI event payload");
#endif

#if defined(CONFIG_WIFI_ESP32_MESH)
BUILD_ASSERT(sizeof(mesh_event_disconnected_t) <= ESP32_WIFI_EVENT_DATA_MAX &&
		     sizeof(mesh_event_toDS_state_t) <= ESP32_WIFI_EVENT_DATA_MAX,
	     "ESP32_WIFI_EVENT_DATA_MAX is too small for a handled mesh event payload");
#endif

struct esp32_wifi_event {
	esp_event_base_t base;
	int32_t id;
	size_t data_size;
	uint8_t data[ESP32_WIFI_EVENT_DATA_MAX];
};

/*
 * Base for the events the driver posts to itself. The work handlers below run
 * on the system workqueue, which is cooperative and therefore preempts the
 * event task, so they must not touch esp32_data.state directly. They post one
 * of these instead and the event task performs the transition, which keeps
 * every state change on a single thread.
 */
static const char esp32_wifi_internal_event[] = "esp32_wifi_internal";
#define ESP32_WIFI_INTERNAL_EVENT ((esp_event_base_t)esp32_wifi_internal_event)

enum esp32_wifi_internal_event_id {
	ESP32_WIFI_EVENT_ROAM_TIMEOUT,
	ESP32_WIFI_EVENT_RSSI_RECOVER,
	ESP32_WIFI_EVENT_AP_CONFIG_BEGIN,
	ESP32_WIFI_EVENT_AP_CONFIG_DONE,
	ESP32_WIFI_EVENT_AP_CONFIG_FAILED,
	ESP32_WIFI_EVENT_CONNECT_RETRY,
	ESP32_WIFI_EVENT_CONNECT_TIMEOUT,
	ESP32_WIFI_EVENT_CONNECT_CANCEL,
	ESP32_WIFI_EVENT_LINK_HOLD_TIMEOUT,
};

#define ESP32_WIFI_CONNECT_ABORT_TIMEOUT_MS 2000
#define ESP32_WIFI_EVENT_REPOST_MS          100

K_MSGQ_DEFINE(esp32_wifi_event_msgq, sizeof(struct esp32_wifi_event),
	      CONFIG_ESP32_WIFI_EVENT_QUEUE_SIZE, 4);

static int esp32_wifi_post_internal_event(enum esp32_wifi_internal_event_id id)
{
	uint32_t seq = (uint32_t)atomic_get(&esp32_data.connect_seq);
	struct esp32_wifi_event evt = {
		.base = ESP32_WIFI_INTERNAL_EVENT,
		.id = id,
		.data_size = sizeof(seq),
	};

	memcpy(evt.data, &seq, sizeof(seq));
	if (k_msgq_put(&esp32_wifi_event_msgq, &evt, K_NO_WAIT) != 0) {
		LOG_WRN("Event queue full, internal event %d dropped", id);
		return -ENOMSG;
	}

	return 0;
}

static K_MUTEX_DEFINE(esp32_wifi_ap_lock);

static int esp32_wifi_post_ap_config_event(enum esp32_wifi_internal_event_id id,
					   k_timeout_t timeout)
{
	uint32_t seq = (uint32_t)atomic_get(&esp32_data.connect_seq);
	struct esp32_wifi_event evt = {
		.base = ESP32_WIFI_INTERNAL_EVENT,
		.id = id,
		.data_size = sizeof(seq),
	};

	memcpy(evt.data, &seq, sizeof(seq));

	return k_msgq_put(&esp32_wifi_event_msgq, &evt, timeout);
}

/*
 * Set the station IPv4 address in the Wi-Fi stack. The address is only reported
 * when it is usable and the station is associated. A static address is usually
 * set before the connection, so the connect handler calls this as well.
 */
static void esp32_wifi_set_sta_ip(void)
{
	if (esp32_data.state != ESP32_STA_CONNECTED) {
		return;
	}

	if (net_if_ipv4_get_global_addr(esp32_wifi_iface, NET_ADDR_PREFERRED) == NULL) {
		return;
	}

	esp_wifi_internal_set_sta_ip();
}

#if defined(CONFIG_NET_IPV4)
#if defined(CONFIG_WIFI_STA_AUTO_DHCPV4)
#define ESP32_WIFI_IPV4_EVENT_MASK                                                                 \
	(NET_EVENT_IPV4_ADDR_ADD | NET_EVENT_IPV4_ACD_SUCCEED | NET_EVENT_IPV4_DHCP_BOUND)
#else
#define ESP32_WIFI_IPV4_EVENT_MASK (NET_EVENT_IPV4_ADDR_ADD | NET_EVENT_IPV4_ACD_SUCCEED)
#endif

static void wifi_event_handler(uint64_t mgmt_event, struct net_if *iface, void *info __unused,
				size_t info_length __unused, void *user_data __unused)
{
	if (iface != esp32_wifi_iface) {
		return;
	}

	switch (mgmt_event) {
	case NET_EVENT_IPV4_ADDR_ADD:
	case NET_EVENT_IPV4_ACD_SUCCEED:
		esp32_wifi_set_sta_ip();
		break;
#if defined(CONFIG_WIFI_STA_AUTO_DHCPV4)
	case NET_EVENT_IPV4_DHCP_BOUND:
		wifi_mgmt_raise_connect_result_event(iface, WIFI_STATUS_CONN_SUCCESS);
		break;
#endif
	default:
		break;
	}
}

NET_MGMT_REGISTER_EVENT_HANDLER(esp32_wifi_events, ESP32_WIFI_IPV4_EVENT_MASK, wifi_event_handler,
				NULL);
#endif /* CONFIG_NET_IPV4 */

static void esp32_wifi_tx_done(uint8_t ifidx, uint8_t *data __unused, uint16_t *data_len __unused,
			       bool status __unused)
{
	struct esp32_wifi_runtime *runtime_data = &esp32_data;

#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
	if (ifidx == ESP_IF_WIFI_AP) {
		runtime_data = &esp32_ap_sta_data;
	}
#else
	ARG_UNUSED(ifidx);
#endif

	k_sem_give(&runtime_data->tx_done_sem);
}

static int esp32_wifi_start(void)
{
	int ret;

	ret = esp_wifi_start();
	if (ret) {
		return ret;
	}

	return esp_wifi_set_tx_done_cb(esp32_wifi_tx_done);
}

static inline struct esp32_wifi_runtime *esp32_wifi_data_get(struct net_if *iface __maybe_unused)
{
#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
	if (iface == esp32_wifi_iface_ap) {
		return &esp32_ap_sta_data;
	}
#endif
	__ASSERT(iface == esp32_wifi_iface, "Invalid interface");
	return &esp32_data;
}

static int esp32_wifi_send(const struct device *dev __unused, struct net_pkt *pkt)
{
	struct esp32_wifi_runtime *data = esp32_wifi_data_get(net_pkt_iface(pkt));
	const size_t pkt_len = net_pkt_get_len(pkt);
	bool ap_running = (data->state == ESP32_AP_STARTED || data->state == ESP32_AP_CONNECTED ||
			   data->state == ESP32_AP_DISCONNECTED);
	/* Roaming keeps the interface up, so frames are still accepted. */
	bool sta_connected =
		(data->state == ESP32_STA_CONNECTED || data->state == ESP32_STA_ROAMING);
	esp_interface_t ifx = ap_running ? ESP_IF_WIFI_AP : ESP_IF_WIFI_STA;
	k_timepoint_t end;
	int ret;
	int err;

#if defined(CONFIG_WIFI_ESP32_MESH)
	/*
	 * With mesh active this shared interface is the root uplink to the
	 * router. Mesh traffic goes through the mesh transport, so send frames
	 * from here out the station regardless of the softAP state. The mesh
	 * stack owns the link state, so the driver's own station/softAP
	 * bookkeeping is not updated and must not gate the transmit.
	 */
	if (esp_wifi_mesh_is_active()) {
		ifx = ESP_IF_WIFI_STA;
		sta_connected = true;
	}
#endif

	if (!sta_connected && !ap_running) {
		return -EIO;
	}

	if (pkt_len > sizeof(data->frame_buf)) {
		LOG_ERR("Packet too large to send: %zu > %zu", pkt_len, sizeof(data->frame_buf));
		ret = -EMSGSIZE;
		goto out;
	}

	k_mutex_lock(&data->send_lock, K_FOREVER);

	/* Read the packet payload */
	if (net_pkt_read(pkt, data->frame_buf, pkt_len) < 0) {
		ret = -EIO;
		goto unlock;
	}

	k_sem_reset(&data->tx_done_sem);
	end = sys_timepoint_calc(K_MSEC(CONFIG_ESP32_WIFI_TX_RETRY_TIMEOUT_MS));

	do {
		err = esp_wifi_internal_tx(ifx, (void *)data->frame_buf, pkt_len);
	} while (err == ESP_ERR_NO_MEM &&
		 k_sem_take(&data->tx_done_sem, sys_timepoint_timeout(end)) == 0);

	if (err != ESP_OK) {
		ret = (err == ESP_ERR_NO_MEM) ? -ENOBUFS : -EIO;
		goto unlock;
	}

	k_mutex_unlock(&data->send_lock);

#if defined(CONFIG_NET_STATISTICS_WIFI)
	data->stats.bytes.sent += pkt_len;
	data->stats.pkts.tx++;
#endif

	LOG_DBG("pkt sent %p len %d", pkt, pkt_len);
	return 0;

unlock:
	k_mutex_unlock(&data->send_lock);
out:

	LOG_ERR("Failed to send packet: %d", ret);
#if defined(CONFIG_NET_STATISTICS_WIFI)
	data->stats.errors.tx++;
#endif
	return ret;
}

/*
 * The receive callbacks run in the Wi-Fi library's task, which also handles
 * management frames and transmit completions. Never block there waiting for
 * a buffer: drop the frame like a full receive ring would, and let the upper
 * layers recover.
 */
static struct net_pkt *esp32_wifi_rx_alloc(struct esp32_wifi_runtime *data, struct net_if *iface,
					   uint16_t len)
{
	struct net_pkt *pkt;

	pkt = net_pkt_rx_alloc_with_buffer(iface, len, NET_AF_UNSPEC, 0, K_NO_WAIT);
	if (pkt == NULL) {
		data->rx_nobuf_drops++;
#if defined(CONFIG_NET_STATISTICS_WIFI)
		data->stats.overrun_count++;
		data->stats.errors.rx++;
#endif
		LOG_WRN_RATELIMIT("RX frame dropped, no free net buffer (%u dropped)",
				  data->rx_nobuf_drops);
	}

	return pkt;
}

static esp_err_t eth_esp32_rx(void *buffer, uint16_t len, void *eb)
{
	struct net_pkt *pkt;

	pkt = esp32_wifi_rx_alloc(&esp32_data, esp32_wifi_iface, len);
	if (pkt == NULL) {
		esp_wifi_internal_free_rx_buffer(eb);
		return -EIO;
	}

	if (net_pkt_write(pkt, buffer, len) < 0) {
		LOG_ERR("Failed to write to net buffer");
		goto pkt_unref;
	}

	if (net_recv_data(esp32_wifi_iface, pkt) < 0) {
		LOG_ERR("Failed to push received data");
		goto pkt_unref;
	}

#if defined(CONFIG_NET_STATISTICS_WIFI)
	esp32_data.stats.bytes.received += len;
	esp32_data.stats.pkts.rx++;
#endif

	esp_wifi_internal_free_rx_buffer(eb);
	return 0;

pkt_unref:
	esp_wifi_internal_free_rx_buffer(eb);
	net_pkt_unref(pkt);

#if defined(CONFIG_NET_STATISTICS_WIFI)
	esp32_data.stats.errors.rx++;
#endif

	return -EIO;
}

#if defined(CONFIG_WIFI_ESP32_MESH)
void esp_wifi_mesh_bind_sta_rx(void)
{
	/*
	 * The mesh stack installs its own station receive callback for mesh
	 * frames. On the root, the station also carries the uplink to the
	 * router, so restore the driver callback to deliver those frames to the
	 * station network interface.
	 */
	esp_wifi_internal_reg_rxcb(ESP_IF_WIFI_STA, eth_esp32_rx);
}
#endif

#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
static esp_err_t wifi_esp32_ap_iface_rx(void *buffer, uint16_t len, void *eb)
{
	struct net_pkt *pkt;

	pkt = esp32_wifi_rx_alloc(&esp32_ap_sta_data, esp32_wifi_iface_ap, len);
	if (pkt == NULL) {
		esp_wifi_internal_free_rx_buffer(eb);
		return -EIO;
	}

	if (net_pkt_write(pkt, buffer, len) < 0) {
		LOG_ERR("Failed to write pkt");
		goto pkt_unref;
	}

	if (net_recv_data(esp32_wifi_iface_ap, pkt) < 0) {
		LOG_ERR("Failed to push received data");
		goto pkt_unref;
	}

#if defined(CONFIG_NET_STATISTICS_WIFI)
	esp32_ap_sta_data.stats.bytes.received += len;
	esp32_ap_sta_data.stats.pkts.rx++;
#endif

	esp_wifi_internal_free_rx_buffer(eb);
	return 0;

pkt_unref:
	esp_wifi_internal_free_rx_buffer(eb);
	net_pkt_unref(pkt);

#if defined(CONFIG_NET_STATISTICS_WIFI)
	esp32_ap_sta_data.stats.errors.rx++;
#endif
	return -EIO;
}
#endif

static void scan_done_handler(const wifi_event_sta_scan_done_t *evt)
{
	esp_err_t ret;
	wifi_ap_record_t ap_record;
	struct wifi_scan_result res = { 0 };

	/*
	 * A NULL scan callback means the scan was triggered internally (for
	 * example by the mesh stack), not through a user scan request. In that
	 * case the scan results belong to the internal consumer, so do not
	 * drain or clear them here.
	 */
	if (esp32_data.scan_cb == NULL) {
		return;
	}

	while ((ret = esp_wifi_scan_get_ap_record(&ap_record)) == ESP_OK) {
		memset(&res, 0, sizeof(struct wifi_scan_result));

		int ssid_len = strnlen(ap_record.ssid, WIFI_SSID_MAX_LEN);

		res.ssid_length = ssid_len;
		strncpy(res.ssid, ap_record.ssid, ssid_len);
		res.rssi = ap_record.rssi;
		res.channel = ap_record.primary;
		res.band = wifi_utils_chan_to_band(res.channel);

		memcpy(res.mac, ap_record.bssid, WIFI_MAC_ADDR_LEN);
		res.mac_length = WIFI_MAC_ADDR_LEN;

		switch (ap_record.authmode) {
		case WIFI_AUTH_OPEN:
			res.security = WIFI_SECURITY_TYPE_NONE;
			break;
		case WIFI_AUTH_OWE:
			res.security = WIFI_SECURITY_TYPE_OWE;
			break;
		case WIFI_AUTH_WPA2_PSK:
			res.security = WIFI_SECURITY_TYPE_PSK;
			break;
		case WIFI_AUTH_WPA3_PSK:
			res.security = WIFI_SECURITY_TYPE_SAE;
			break;
		case WIFI_AUTH_WPA_WPA2_PSK:
		case WIFI_AUTH_WPA2_WPA3_PSK:
			res.security = WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL;
			break;
		case WIFI_AUTH_DPP:
			res.security = WIFI_SECURITY_TYPE_DPP;
			break;
		case WIFI_AUTH_WAPI_PSK:
			res.security = WIFI_SECURITY_TYPE_WAPI;
			break;
		case WIFI_AUTH_WPA_ENTERPRISE:
		case WIFI_AUTH_WPA2_ENTERPRISE:
			res.security = WIFI_SECURITY_TYPE_EAP;
			break;
		case WIFI_AUTH_WPA3_ENTERPRISE:
			res.security = WIFI_SECURITY_TYPE_EAP;
			res.wpa3_ent_type = WIFI_WPA3_ENTERPRISE_ONLY;
			break;
		case WIFI_AUTH_WPA2_WPA3_ENTERPRISE:
			res.security = WIFI_SECURITY_TYPE_EAP;
			res.wpa3_ent_type = WIFI_WPA3_ENTERPRISE_NA;
			break;
		case WIFI_AUTH_WPA3_ENT_192:
			res.security = WIFI_SECURITY_TYPE_EAP;
			res.wpa3_ent_type = WIFI_WPA3_ENTERPRISE_SUITEB_192;
			break;
		case WIFI_AUTH_WEP:
			res.security = WIFI_SECURITY_TYPE_WEP;
			break;
		case WIFI_AUTH_WPA_PSK:
			res.security = WIFI_SECURITY_TYPE_WPA_PSK;
			break;
		default:
			res.security = WIFI_SECURITY_TYPE_UNKNOWN;
			break;
		}

		esp32_data.scan_cb(esp32_data.scan_iface, 0, &res);

		/* ensure notifications get delivered */
		k_yield();
	}

	if (ret != ESP_FAIL) {
		LOG_WRN("scan fetch failed unexpectedly: %d", ret);
	}

	/* Ensure the hardware releases any records we didn't fetch */
	esp_wifi_clear_ap_list();

	/* Report end of scan; the internal-scan case already returned above. */
	esp32_data.scan_cb(esp32_data.scan_iface, evt->status != 0 ? -EIO : 0, NULL);
	esp32_data.scan_cb = NULL;
}

#if defined(CONFIG_ESP32_WIFI_SIGNAL_CHANGE_EVENT)
/* Weakest signal worth watching for; below this the link is gone anyway. */
#define ESP32_WIFI_RSSI_THRESHOLD_MIN (-99)

/* The library's watch fires once, so callers pass the threshold to arm next. */
static void esp32_wifi_arm_rssi_threshold(int threshold)
{
	esp_err_t ret;

	if (threshold < ESP32_WIFI_RSSI_THRESHOLD_MIN) {
		/* The ladder is exhausted. Leave the watch disarmed so the event
		 * does not repeat at the floor, and let the recovery poll arm it
		 * again once the signal improves.
		 */
		esp32_data.rssi_threshold = ESP32_WIFI_RSSI_THRESHOLD_MIN;
		return;
	}

	esp32_data.rssi_threshold = threshold;

	ret = esp_wifi_set_rssi_threshold(threshold);
	if (ret != ESP_OK) {
		LOG_WRN("Failed to arm low RSSI watch at %d dBm (%d)", threshold, ret);
	}
}

/* The watch only fires on the way down, so recovery has to be polled. */
static void esp32_wifi_rssi_recover_work(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)esp32_wifi_post_internal_event(ESP32_WIFI_EVENT_RSSI_RECOVER);
}

/* Runs on the event task; see esp32_wifi_internal_event. */
static void esp32_wifi_handle_rssi_recover(void)
{
	wifi_ap_record_t ap_info;

	if (esp32_data.state != ESP32_STA_CONNECTED) {
		return;
	}

	if (esp_wifi_sta_get_ap_info(&ap_info) != ESP_OK) {
		goto resample;
	}

	/* Recover only once the signal is a full step clear of the threshold.
	 * Comparing against the threshold itself re-arms on a single sample one
	 * dBm above it, which restarts the whole ladder and repeats the signal
	 * change event on every dip of a link hovering at the threshold.
	 */
	if (ap_info.rssi > CONFIG_ESP32_WIFI_LOW_RSSI_THRESHOLD +
				   CONFIG_ESP32_WIFI_LOW_RSSI_THRESHOLD_STEP) {
		LOG_DBG("AP signal recovered to %d dBm, restoring the low RSSI watch",
			ap_info.rssi);
		esp32_wifi_arm_rssi_threshold(CONFIG_ESP32_WIFI_LOW_RSSI_THRESHOLD);
		return;
	}

resample:
	k_work_reschedule(&esp32_data.rssi_recover_work,
			  K_MSEC(CONFIG_ESP32_WIFI_RSSI_RECOVER_INTERVAL_MS));
}

static void esp_wifi_handle_sta_bss_rssi_low_event(void *event_data)
{
	wifi_event_bss_rssi_low_t *event = (wifi_event_bss_rssi_low_t *)event_data;

	LOG_DBG("AP RSSI dropped to %d dBm", (int)event->rssi);

	/* The application decides; the driver never picks an AP on its own. */
	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_SIGNAL_CHANGE, esp32_wifi_iface, NULL, 0);

	esp32_wifi_arm_rssi_threshold(esp32_data.rssi_threshold -
				      CONFIG_ESP32_WIFI_LOW_RSSI_THRESHOLD_STEP);

	k_work_reschedule(&esp32_data.rssi_recover_work,
			  K_MSEC(CONFIG_ESP32_WIFI_RSSI_RECOVER_INTERVAL_MS));
}
#endif /* CONFIG_ESP32_WIFI_SIGNAL_CHANGE_EVENT */

#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
static void esp32_wifi_handle_connect_retry(void);

/* A stalled BSS transition is reported by nothing, so bound it here: report the
 * link as lost and fall back to the configured reconnect policy.
 */
static void esp32_wifi_roam_timeout_work(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)esp32_wifi_post_internal_event(ESP32_WIFI_EVENT_ROAM_TIMEOUT);
}

/* Runs on the event task; see esp32_wifi_internal_event. */
static void esp32_wifi_handle_roam_timeout(void)
{
	if (esp32_data.state != ESP32_STA_ROAMING) {
		return;
	}

	LOG_WRN("BSS transition did not complete, reporting the link as lost");

	if (IS_ENABLED(CONFIG_ESP32_WIFI_SKIP_DHCP_ON_ROAMING)) {
		net_if_dormant_on(esp32_wifi_iface);
#if defined(CONFIG_WIFI_STA_AUTO_DHCPV4)
		net_dhcpv4_stop(esp32_wifi_iface);
#endif
	}

	if (IS_ENABLED(CONFIG_ESP32_WIFI_STA_RECONNECT) && !esp32_data.disconnect_requested) {
		esp32_data.connect_auto = true;
		esp32_data.state = ESP32_STA_CONNECTING;
		esp32_wifi_handle_connect_retry();
	} else {
		esp32_data.state = ESP32_STA_STARTED;
		if (esp32_data.disconnect_requested) {
			(void)esp_wifi_disconnect();
		}
	}

	/* Only report the lost link if the disconnect handler did not already
	 * do it. It returns early, leaving the application untold, just when
	 * the address is kept across the transition.
	 */
	if (IS_ENABLED(CONFIG_ESP32_WIFI_SKIP_DHCP_ON_ROAMING)) {
		wifi_mgmt_raise_disconnect_result_event(esp32_wifi_iface,
							esp32_data.disconnect_requested
								? WIFI_REASON_DISCONN_USER_REQUEST
								: WIFI_REASON_DISCONN_UNSPECIFIED);
	}
}
#endif /* CONFIG_ESP32_WIFI_WNM_SUPPORT */

static void esp32_wifi_connect_retry_work(struct k_work *work)
{
	if (esp32_wifi_post_internal_event(ESP32_WIFI_EVENT_CONNECT_RETRY) != 0) {
		(void)k_work_reschedule(k_work_delayable_from_work(work),
					K_MSEC(ESP32_WIFI_EVENT_REPOST_MS));
	}
}

static void esp32_wifi_connect_timeout_work(struct k_work *work)
{
	if (esp32_wifi_post_internal_event(ESP32_WIFI_EVENT_CONNECT_TIMEOUT) != 0) {
		(void)k_work_reschedule(k_work_delayable_from_work(work),
					K_MSEC(ESP32_WIFI_EVENT_REPOST_MS));
	}
}

#if defined(ESP32_WIFI_LINK_HOLD)
static void esp32_wifi_link_hold_work(struct k_work *work)
{
	if (esp32_wifi_post_internal_event(ESP32_WIFI_EVENT_LINK_HOLD_TIMEOUT) != 0) {
		(void)k_work_reschedule(k_work_delayable_from_work(work),
					K_MSEC(ESP32_WIFI_EVENT_REPOST_MS));
	}
}
#endif

/* Takes the interface down if a held link did not come back. Returns whether
 * a link was held, which the caller then reports as lost.
 */
static bool esp32_wifi_link_hold_release(void)
{
#if defined(ESP32_WIFI_LINK_HOLD)
	if (!esp32_data.link_held) {
		return false;
	}

	esp32_data.link_held = false;
	(void)k_work_cancel_delayable(&esp32_data.link_hold_work);
	net_if_dormant_on(esp32_wifi_iface);
#if defined(CONFIG_WIFI_STA_AUTO_DHCPV4)
	net_dhcpv4_stop(esp32_wifi_iface);
#endif
	return true;
#else
	return false;
#endif
}

static void esp32_wifi_connect_end(void)
{
	(void)k_work_cancel_delayable(&esp32_data.connect_retry_work);
	(void)k_work_cancel_delayable(&esp32_data.connect_timeout_work);
}

static void esp32_wifi_connect_abort_done(uint8_t state)
{
	esp32_wifi_connect_end();
	(void)esp32_wifi_link_hold_release();
	esp32_data.state = state;
	if (!esp32_data.connect_auto) {
		struct wifi_status result = {
			.conn_status = esp32_data.connect_abort_status,
			.reason_code = esp32_data.connect_reason,
		};

		wifi_mgmt_raise_connect_result_status_event(esp32_wifi_iface, &result);
	} else {
		wifi_mgmt_raise_disconnect_result_event(esp32_wifi_iface,
							WIFI_REASON_DISCONN_USER_REQUEST);
	}
}

/* Reports the result once the attempt in flight, if any, has ended. */
static void esp32_wifi_connect_abort(enum wifi_conn_status status)
{
	struct k_work_sync sync;

	(void)k_work_cancel_delayable_sync(&esp32_data.connect_retry_work, &sync);
	(void)k_work_cancel_delayable_sync(&esp32_data.connect_timeout_work, &sync);
	esp32_wifi_connect_end();
	atomic_inc(&esp32_data.connect_seq);
	esp32_data.connect_abort_status = status;

	if (esp32_data.connect_in_backoff) {
		esp32_wifi_connect_abort_done(ESP32_STA_STARTED);
		return;
	}

	esp32_data.state = ESP32_STA_DISCONNECTING;
	(void)k_work_reschedule(&esp32_data.connect_timeout_work,
				K_MSEC(ESP32_WIFI_CONNECT_ABORT_TIMEOUT_MS));
	(void)esp_wifi_disconnect();
}

/* Short delay after each of the first three failures, then a growing
 * delay once more than three consecutive attempts have failed.
 */
static void esp32_wifi_schedule_connect_retry(void)
{
	static const uint16_t backoff_ms[] = {100, 500, 1000};
	uint32_t delay_ms;
	uint8_t disables;

	if (esp32_data.connect_failures < UINT8_MAX) {
		esp32_data.connect_failures++;
	}

	delay_ms = backoff_ms[MIN(esp32_data.connect_failures, ARRAY_SIZE(backoff_ms)) - 1U];

	if (esp32_data.connect_failures > 3U) {
		disables = esp32_data.connect_failures - 3U;

		if (disables > 50U) {
			delay_ms = 300000U;
		} else if (disables > 10U) {
			delay_ms = 120000U;
		} else if (disables > 5U) {
			delay_ms = 90000U;
		} else if (disables > 3U) {
			delay_ms = 60000U;
		} else if (disables > 2U) {
			delay_ms = 30000U;
		} else if (disables > 1U) {
			delay_ms = 20000U;
		} else {
			delay_ms = 10000U;
		}
	}

	esp32_data.connect_in_backoff = true;
	(void)k_work_reschedule(&esp32_data.connect_retry_work, K_MSEC(delay_ms));
}

/* Runs on the event task, see esp32_wifi_internal_event. */
static void esp32_wifi_handle_connect_retry(void)
{
	if (esp32_data.state != ESP32_STA_CONNECTING) {
		return;
	}

	esp32_data.connect_in_backoff = false;

	if (esp_wifi_connect() != ESP_OK) {
		if (esp32_data.connect_auto) {
			LOG_DBG("Reconnection attempt not started, retrying");
			esp32_wifi_schedule_connect_retry();
			return;
		}
		esp32_wifi_connect_end();
		esp32_data.state = ESP32_STA_STARTED;
		wifi_mgmt_raise_connect_result_event(esp32_wifi_iface, WIFI_STATUS_CONN_FAIL);
	}
}

/* Runs on the event task, see esp32_wifi_internal_event. */
static void esp32_wifi_handle_connect_cancel(void)
{
	if (esp32_data.state == ESP32_STA_CONNECTING) {
		esp32_wifi_connect_abort(WIFI_STATUS_CONN_FAIL);
	} else if (esp32_data.state == ESP32_STA_CONNECTED) {
		(void)esp_wifi_disconnect();
	} else if (esp32_data.state == ESP32_STA_ROAMING) {
		(void)esp_wifi_disconnect();
#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
		(void)k_work_reschedule(&esp32_data.roam_timeout_work,
					K_MSEC(ESP32_WIFI_CONNECT_ABORT_TIMEOUT_MS));
#endif
	}
}

/* Runs on the event task, see esp32_wifi_internal_event. */
static void esp32_wifi_handle_connect_timeout(void)
{
	if (esp32_data.state == ESP32_STA_DISCONNECTING) {
		esp32_wifi_connect_abort_done(ESP32_STA_STARTED);
	} else if (esp32_data.state == ESP32_STA_CONNECTING && !esp32_data.connect_auto) {
		esp32_wifi_connect_abort(WIFI_STATUS_CONN_TIMEOUT);
	}
}

#if defined(ESP32_WIFI_LINK_HOLD)
/* Runs on the event task, see esp32_wifi_internal_event. */
static void esp32_wifi_handle_link_hold_timeout(void)
{
	if (!esp32_wifi_link_hold_release()) {
		return;
	}

	LOG_WRN("Link not back, reporting it as lost");
	wifi_mgmt_raise_disconnect_result_event(esp32_wifi_iface, WIFI_REASON_DISCONN_UNSPECIFIED);
}
#endif

/* Failures that may clear on the next attempt. A missing access point is
 * reported once two consecutive scans do not find it. Without a connect
 * timeout only the short retries are made.
 */
static bool esp32_wifi_connect_may_retry(uint8_t reason)
{
	if (esp32_data.connect_retry_short && esp32_data.connect_failures >= 3U) {
		return false;
	}

	switch (reason) {
	case WIFI_REASON_NO_AP_FOUND:
		return !esp32_data.connect_no_ap;
	case WIFI_REASON_AUTH_EXPIRE:
	case WIFI_REASON_ASSOC_TOOMANY:
	case WIFI_REASON_CLASS2_FRAME_FROM_NONAUTH_STA:
	case WIFI_REASON_CLASS3_FRAME_FROM_NONASSOC_STA:
	case WIFI_REASON_AUTH_FAIL:
	case WIFI_REASON_ASSOC_FAIL:
	case WIFI_REASON_CONNECTION_FAIL:
	case WIFI_REASON_ASSOC_COMEBACK_TIME_TOO_LONG:
		return true;
	default:
		return false;
	}
}

static void esp_wifi_handle_sta_connect_event(void *event_data)
{
	ARG_UNUSED(event_data);

	if (esp32_data.state == ESP32_STA_DISCONNECTING) {
		LOG_DBG("Connected while aborting the attempt");
		return;
	}
#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
	bool roamed = (esp32_data.state == ESP32_STA_ROAMING);

	if (roamed) {
		(void)k_work_cancel_delayable(&esp32_data.roam_timeout_work);
	}
#endif

	esp32_wifi_connect_end();
	esp32_data.connect_failures = 0;
	esp32_data.connect_no_ap = false;
	esp32_data.connect_in_backoff = false;
	esp32_data.state = ESP32_STA_CONNECTED;
	net_if_dormant_off(esp32_wifi_iface);
	esp32_wifi_set_sta_ip();
#if defined(CONFIG_ESP32_WIFI_SIGNAL_CHANGE_EVENT)
	esp32_wifi_arm_rssi_threshold(CONFIG_ESP32_WIFI_LOW_RSSI_THRESHOLD);
#endif

#if defined(ESP32_WIFI_LINK_HOLD)
	/* Back in time: the interface and its address never changed. */
	if (esp32_data.link_held) {
		esp32_data.link_held = false;
		(void)k_work_cancel_delayable(&esp32_data.link_hold_work);
		LOG_INF("Link back");
		return;
	}
#endif

#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
	/* The application was never told the link went down, so renewing the
	 * address here is exactly what keeping it was meant to avoid.
	 */
	if (roamed) {
		LOG_DBG("Roaming complete");

		if (IS_ENABLED(CONFIG_ESP32_WIFI_SKIP_DHCP_ON_ROAMING)) {
			return;
		}
	}
#endif

#if defined(CONFIG_WIFI_STA_AUTO_DHCPV4)
	net_dhcpv4_start(esp32_wifi_iface);
#else
	wifi_mgmt_raise_connect_result_event(esp32_wifi_iface, WIFI_STATUS_CONN_SUCCESS);
#endif
}

/* A transition the supplicant drives itself, which it reconnects from on its
 * own, so the driver must not start a reconnect. WIFI_REASON_ROAMING is the
 * library's own code and always means that. WIFI_REASON_BSS_TRANSITION_DISASSOC
 * is the standard 802.11 reason 12, which an access point also sends on its own
 * in a disassociation frame, so it only means a transition while one is in
 * progress: the caller qualifies it on the station having been connected.
 */
static inline bool esp32_wifi_is_roaming_reason(uint16_t reason)
{
#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
	return reason == WIFI_REASON_BSS_TRANSITION_DISASSOC || reason == WIFI_REASON_ROAMING;
#else
	ARG_UNUSED(reason);
	return false;
#endif
}

static void esp_wifi_handle_sta_disconnect_event(void *event_data)
{
	wifi_event_sta_disconnected_t *event = (wifi_event_sta_disconnected_t *)event_data;
	struct wifi_status result = {0};
	bool roaming = esp32_wifi_is_roaming_reason(event->reason) &&
		       esp32_data.state == ESP32_STA_CONNECTED;
	bool link_lost = false;

#if defined(CONFIG_WIFI_ESP32_MESH)
	/* The mesh stack owns the station link and reconnects on its own. */
	if (esp_wifi_mesh_is_active()) {
		return;
	}
#endif

	if (esp32_data.state == ESP32_STA_DISCONNECTING) {
		if (event->reason == WIFI_REASON_ASSOC_LEAVE ||
		    event->reason == WIFI_REASON_AUTH_LEAVE ||
		    event->reason == WIFI_REASON_STA_LEAVING) {
			esp32_wifi_connect_abort_done(ESP32_STA_STARTED);
		}
		LOG_DBG("Aborted connection attempt ended (%d)", event->reason);
		return;
	}

	if (esp32_data.state == ESP32_STA_CONNECTED && event->reason != WIFI_REASON_ASSOC_LEAVE) {
		LOG_WRN("Link lost, reason %u, RSSI %d", event->reason, event->rssi);
	}

#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
	if (roaming) {
		/* The supplicant reconnects on its own; bound the wait. */
		esp32_data.state = ESP32_STA_ROAMING;
		k_work_reschedule(&esp32_data.roam_timeout_work,
				  K_MSEC(CONFIG_ESP32_WIFI_ROAM_TIMEOUT_MS));

		if (IS_ENABLED(CONFIG_ESP32_WIFI_SKIP_DHCP_ON_ROAMING)) {
			/* Same subnet, so the address stays valid. */
			LOG_DBG("Roaming to another AP, keeping the IP configuration");
			return;
		}
	} else {
		(void)k_work_cancel_delayable(&esp32_data.roam_timeout_work);
	}
#endif
#if defined(CONFIG_ESP32_WIFI_SIGNAL_CHANGE_EVENT)
	(void)k_work_cancel_delayable(&esp32_data.rssi_recover_work);
#endif

#if defined(ESP32_WIFI_LINK_HOLD)
	/* Keep the interface and its address while the station reconnects. */
	if (esp32_data.state == ESP32_STA_CONNECTED && !esp32_data.disconnect_requested &&
	    event->reason != WIFI_REASON_ASSOC_LEAVE) {
		esp32_data.link_held = true;
		k_work_reschedule(&esp32_data.link_hold_work,
				  K_MSEC(CONFIG_ESP32_WIFI_STA_LINK_HOLD_MS));
		esp32_data.connect_auto = true;
		esp32_data.state = ESP32_STA_CONNECTING;
		esp32_wifi_handle_connect_retry();
		return;
	}
#endif

	/* The library's own reason codes start at WIFI_REASON_BEACON_TIMEOUT. */
	if (esp32_data.state == ESP32_STA_CONNECTING &&
	    event->reason < WIFI_REASON_BEACON_TIMEOUT) {
		esp32_data.connect_reason = event->reason;
	}

	/* Losing a link the application believes is up: report a disconnect
	 * rather than a failed connection attempt.
	 */
	if (esp32_data.state == ESP32_STA_CONNECTED || esp32_data.state == ESP32_STA_ROAMING) {
		link_lost = true;
		net_if_dormant_on(esp32_wifi_iface);
#if defined(CONFIG_WIFI_STA_AUTO_DHCPV4)
		net_dhcpv4_stop(esp32_wifi_iface);
#endif
		switch (event->reason) {
		case WIFI_REASON_ASSOC_LEAVE:
			result.disconn_reason = WIFI_REASON_DISCONN_USER_REQUEST;
			break;
		case WIFI_REASON_AUTH_LEAVE:
			result.disconn_reason = WIFI_REASON_DISCONN_AP_LEAVING;
			break;
		case WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY:
			result.disconn_reason = WIFI_REASON_DISCONN_INACTIVITY;
			break;
		default:
			result.disconn_reason = WIFI_REASON_DISCONN_UNSPECIFIED;
			break;
		}
		if (esp32_data.disconnect_requested) {
			result.disconn_reason = WIFI_REASON_DISCONN_USER_REQUEST;
		}
		wifi_mgmt_raise_disconnect_result_event(esp32_wifi_iface, result.status);
	} else if (esp32_data.state == ESP32_STA_CONNECTING &&
		   (esp32_wifi_connect_may_retry(event->reason) || esp32_data.connect_auto)) {
		LOG_DBG("Connection attempt failed (%d), retrying", event->reason);
		esp32_data.connect_no_ap = (event->reason == WIFI_REASON_NO_AP_FOUND);
		esp32_wifi_schedule_connect_retry();
		return;
	} else if (esp32_data.state == ESP32_STA_CONNECTING) {
		esp32_wifi_connect_end();
		switch (event->reason) {
		case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
			result.conn_status = WIFI_STATUS_CONN_WRONG_PASSWORD;
			break;
		case WIFI_REASON_HANDSHAKE_TIMEOUT:
		case WIFI_REASON_AUTH_EXPIRE:
			result.conn_status = WIFI_STATUS_CONN_TIMEOUT;
			break;
		case WIFI_REASON_NO_AP_FOUND:
		case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
		case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
		case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
			result.conn_status = WIFI_STATUS_CONN_AP_NOT_FOUND;
			break;
		case WIFI_REASON_MIC_FAILURE:
		default:
			result.conn_status = WIFI_STATUS_CONN_FAIL;
			break;
		}
		LOG_DBG("Connection attempt failed (%d)", event->reason);
		esp32_data.state = ESP32_STA_STARTED;
		result.reason_code = esp32_data.connect_reason;
		wifi_mgmt_raise_connect_result_status_event(esp32_wifi_iface, &result);
		return;
	}
	LOG_DBG("Disconnect reason: %d", event->reason);

	/* The supplicant is already connecting, so keep ESP32_STA_ROAMING until
	 * it reports back or the transition times out.
	 */
	if (!roaming) {
		if (IS_ENABLED(CONFIG_ESP32_WIFI_STA_RECONNECT) && link_lost &&
		    !esp32_data.disconnect_requested &&
		    (event->reason != WIFI_REASON_ASSOC_LEAVE)) {
			esp32_data.connect_auto = true;
			esp32_data.state = ESP32_STA_CONNECTING;
			esp32_wifi_handle_connect_retry();
		} else {
			esp32_data.state = ESP32_STA_STARTED;
		}
	}
}

static void esp_wifi_handle_ap_connect_event(void *event_data)
{
#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
	struct net_if *iface = esp32_wifi_iface_ap;
	wifi_rxcb_t esp32_rx = wifi_esp32_ap_iface_rx;
#else
	struct net_if *iface = esp32_wifi_iface;
	wifi_rxcb_t esp32_rx = eth_esp32_rx;
#endif
	wifi_event_ap_staconnected_t *event = (wifi_event_ap_staconnected_t *)event_data;

	LOG_DBG("Station " MACSTR " join, AID=%d", MAC2STR(event->mac), event->aid);

	wifi_sta_list_t sta_list;
	struct wifi_ap_sta_info sta_info;

	sta_info.link_mode = WIFI_LINK_MODE_UNKNOWN;
	sta_info.twt_capable = false; /* Only support in 802.11ax */
	sta_info.mac_length = WIFI_MAC_ADDR_LEN;
	memcpy(sta_info.mac, event->mac, WIFI_MAC_ADDR_LEN);

	/* Expect the return value to always be ESP_OK,
	 * since it is called in esp_wifi_event_handler()
	 */
	(void)esp_wifi_ap_get_sta_list(&sta_list);
	for (int i = 0; i < sta_list.num; i++) {
		wifi_sta_info_t *sta = &sta_list.sta[i];

		if (memcmp(event->mac, sta->mac, WIFI_MAC_ADDR_LEN) == 0) {
			if (sta->phy_11n) {
				sta_info.link_mode = WIFI_4;
			} else if (sta->phy_11g) {
				sta_info.link_mode = WIFI_3;
			} else if (sta->phy_11b) {
				sta_info.link_mode = WIFI_1;
			} else {
				sta_info.link_mode = WIFI_LINK_MODE_UNKNOWN;
			}
			break;
		}
	}

	wifi_mgmt_raise_ap_sta_connected_event(iface, &sta_info);

#if defined(CONFIG_WIFI_ESP32_MESH)
	if (esp_wifi_mesh_is_active()) {
		return;
	}
#endif
	if (esp32_data.ap_connection_cnt++ == 0) {
		esp_wifi_internal_reg_rxcb(ESP_IF_WIFI_AP, esp32_rx);
	}
}

static void esp_wifi_handle_ap_disconnect_event(void *event_data)
{
#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
	struct net_if *iface = esp32_wifi_iface_ap;
#else
	struct net_if *iface = esp32_wifi_iface;
#endif
	wifi_event_ap_stadisconnected_t *event = (wifi_event_ap_stadisconnected_t *)event_data;

	LOG_DBG("station " MACSTR " leave, AID=%d", MAC2STR(event->mac), event->aid);
	struct wifi_ap_sta_info sta_info;

	sta_info.link_mode = WIFI_LINK_MODE_UNKNOWN;
	sta_info.twt_capable = false; /* Only support in 802.11ax */
	sta_info.mac_length = WIFI_MAC_ADDR_LEN;
	memcpy(sta_info.mac, event->mac, WIFI_MAC_ADDR_LEN);
	wifi_mgmt_raise_ap_sta_disconnected_event(iface, &sta_info);

#if defined(CONFIG_WIFI_ESP32_MESH)
	if (esp_wifi_mesh_is_active()) {
		return;
	}
#endif
	if (--esp32_data.ap_connection_cnt == 0) {
		esp_wifi_internal_reg_rxcb(ESP_IF_WIFI_AP, NULL);
	}
}

#if defined(CONFIG_ESP32_WIFI_ENTERPRISE)
static K_MUTEX_DEFINE(esp32_wifi_enterprise_lock);

static bool esp32_wifi_is_enterprise_security(enum wifi_security_type security)
{
	switch (security) {
	case WIFI_SECURITY_TYPE_EAP_TLS:
	case WIFI_SECURITY_TYPE_EAP_PEAP_MSCHAPV2:
	case WIFI_SECURITY_TYPE_EAP_PEAP_GTC:
	case WIFI_SECURITY_TYPE_EAP_TTLS_MSCHAPV2:
	case WIFI_SECURITY_TYPE_EAP_PEAP_TLS:
		return true;
	default:
		return false;
	}
}

static esp_eap_method_t esp32_wifi_enterprise_method(enum wifi_security_type security)
{
	switch (security) {
	case WIFI_SECURITY_TYPE_EAP_TLS:
		return ESP_EAP_TYPE_TLS;
	case WIFI_SECURITY_TYPE_EAP_PEAP_MSCHAPV2:
	case WIFI_SECURITY_TYPE_EAP_PEAP_GTC:
	case WIFI_SECURITY_TYPE_EAP_PEAP_TLS:
		return ESP_EAP_TYPE_PEAP;
	case WIFI_SECURITY_TYPE_EAP_TTLS_MSCHAPV2:
		return ESP_EAP_TYPE_TTLS;
	default:
		return ESP_EAP_TYPE_NONE;
	}
}

static int esp32_wifi_enterprise_err(const char *what, esp_err_t err)
{
	LOG_ERR("%s failed (%d)", what, err);
	return -EIO;
}

static void esp32_wifi_free_cred(uint8_t *cred, uint32_t cred_len)
{
	if (cred != NULL) {
		mbedtls_platform_zeroize(cred, cred_len);
		k_free(cred);
	}
}

static int esp32_wifi_disable_enterprise(struct esp32_wifi_runtime *data)
{
	esp_err_t err = esp_wifi_sta_enterprise_disable();

	if (err != ESP_OK) {
		return esp32_wifi_enterprise_err("Disable Enterprise authentication", err);
	}

	data->enterprise_enabled = false;

	esp32_wifi_free_cred(data->key_passwd, data->key_passwd_len);
	data->key_passwd = NULL;
	data->key_passwd_len = 0;

	return 0;
}

static void esp32_wifi_clear_enterprise_creds(struct esp32_wifi_runtime *data)
{
	struct wifi_enterprise_creds_params *certs = &data->enterprise_creds;

	esp32_wifi_free_cred(certs->ca_cert, certs->ca_cert_len);
	esp32_wifi_free_cred(certs->client_cert, certs->client_cert_len);
	esp32_wifi_free_cred(certs->client_key, certs->client_key_len);

	memset(&data->enterprise_creds, 0, sizeof(data->enterprise_creds));
}

static int esp32_wifi_copy_enterprise_cred(uint8_t **dst, uint32_t *dst_len,
					   const uint8_t *src, uint32_t src_len)
{
	uint8_t *copy;

	*dst = NULL;
	*dst_len = 0;

	if (src == NULL || src_len == 0) {
		return 0;
	}

	copy = k_malloc(src_len);
	if (copy == NULL) {
		return -ENOMEM;
	}

	memcpy(copy, src, src_len);
	*dst = copy;
	*dst_len = src_len;

	return 0;
}

static int esp32_wifi_configure_enterprise_certs(struct esp32_wifi_runtime *data,
						 struct wifi_connect_req_params *params,
						 esp_eap_method_t method)
{
	esp_err_t err;

	if (params->verify_peer_cert &&
	    data->enterprise_creds.ca_cert && data->enterprise_creds.ca_cert_len > 0) {
		err = esp_eap_client_set_ca_cert(data->enterprise_creds.ca_cert,
						 data->enterprise_creds.ca_cert_len);
		if (err != ESP_OK) {
			return esp32_wifi_enterprise_err("Set Enterprise CA certificate", err);
		}
	} else {
		esp_eap_client_clear_ca_cert();
	}

	if ((method == ESP_EAP_TYPE_TLS ||
	     params->security == WIFI_SECURITY_TYPE_EAP_PEAP_TLS) &&
	    data->enterprise_creds.client_cert && data->enterprise_creds.client_key) {
		if (params->key_passwd != NULL && params->key_passwd_length > 0) {
			data->key_passwd = k_malloc(params->key_passwd_length + 1U);
			if (data->key_passwd == NULL) {
				return -ENOMEM;
			}

			memcpy(data->key_passwd, params->key_passwd, params->key_passwd_length);
			data->key_passwd[params->key_passwd_length] = '\0';
			data->key_passwd_len = params->key_passwd_length;
		}

		err = esp_eap_client_set_certificate_and_key(
			data->enterprise_creds.client_cert, data->enterprise_creds.client_cert_len,
			data->enterprise_creds.client_key, data->enterprise_creds.client_key_len,
			data->key_passwd, data->key_passwd_len);
		if (err != ESP_OK) {
			return esp32_wifi_enterprise_err("Set Enterprise client certificate", err);
		}
	} else {
		esp_eap_client_clear_certificate_and_key();
	}

	return 0;
}

static int esp32_wifi_configure_enterprise_identity(struct wifi_connect_req_params *params)
{
	esp_err_t err;

	if (params->anon_id && params->aid_length > 0) {
		err = esp_eap_client_set_identity(params->anon_id, params->aid_length);
	} else if (params->eap_identity && params->eap_id_length > 0) {
		err = esp_eap_client_set_identity(params->eap_identity, params->eap_id_length);
	} else {
		err = ESP_OK;
	}

	if (err != ESP_OK) {
		return esp32_wifi_enterprise_err("Set Enterprise identity", err);
	}

	if (params->eap_identity && params->eap_id_length > 0) {
		err = esp_eap_client_set_username(params->eap_identity, params->eap_id_length);
		if (err != ESP_OK) {
			return esp32_wifi_enterprise_err("Set Enterprise username", err);
		}
	}

	if (params->eap_password && params->eap_passwd_length > 0) {
		err = esp_eap_client_set_password(params->eap_password, params->eap_passwd_length);
		if (err != ESP_OK) {
			return esp32_wifi_enterprise_err("Set Enterprise password", err);
		}
	}

	return 0;
}

static int esp32_wifi_configure_enterprise_authmode(struct esp32_wifi_runtime *data,
						    struct wifi_connect_req_params *params,
						    wifi_config_t *wifi_config)
{
	esp_err_t err;

	switch (params->wpa3_ent_mode) {
	case WIFI_WPA3_ENTERPRISE_NA:
		wifi_config->sta.threshold.authmode = WIFI_AUTH_WPA2_ENTERPRISE;
		wifi_config->sta.pmf_cfg.required = params->mfp == WIFI_MFP_REQUIRED;
		data->status.security = WIFI_AUTH_WPA2_ENTERPRISE;
		break;
	case WIFI_WPA3_ENTERPRISE_SUITEB:
		LOG_ERR("WPA3 Enterprise Suite-B mode is not supported by "
			"the ESP32 Wi-Fi driver");
		return -ENOTSUP;
	case WIFI_WPA3_ENTERPRISE_ONLY:
		wifi_config->sta.threshold.authmode = WIFI_AUTH_WPA3_ENTERPRISE;
		wifi_config->sta.pmf_cfg.capable = true;
		wifi_config->sta.pmf_cfg.required = true;
		data->status.security = WIFI_AUTH_WPA3_ENTERPRISE;
		break;
	case WIFI_WPA3_ENTERPRISE_SUITEB_192:
		if (!IS_ENABLED(CONFIG_ESP32_WIFI_SUITE_B_192)) {
			LOG_ERR("WPA3 Enterprise 192-bit mode requires "
				"CONFIG_ESP32_WIFI_SUITE_B_192");
			return -EINVAL;
		}
		err = esp_eap_client_set_suiteb_192bit_certification(true);
		if (err != ESP_OK) {
			return esp32_wifi_enterprise_err("Set Enterprise "
				"Suite-B 192-bit mode", err);
		}
		wifi_config->sta.threshold.authmode = WIFI_AUTH_WPA3_ENT_192;
		wifi_config->sta.pmf_cfg.capable = true;
		wifi_config->sta.pmf_cfg.required = true;
		data->status.security = WIFI_AUTH_WPA3_ENT_192;
		break;
	default:
		LOG_ERR("WPA3 Enterprise mode not supported");
		return -EINVAL;
	}

	return 0;
}

static int esp32_wifi_configure_enterprise(struct esp32_wifi_runtime *data,
					   struct wifi_connect_req_params *params,
					   wifi_config_t *wifi_config)
{
	esp_eap_method_t method = esp32_wifi_enterprise_method(params->security);
	esp_err_t err;

	if (method == ESP_EAP_TYPE_NONE) {
		LOG_ERR("Enterprise authentication method not supported");
		return -EINVAL;
	}

	if ((method == ESP_EAP_TYPE_PEAP || method == ESP_EAP_TYPE_TTLS) &&
	    (!params->eap_identity || params->eap_id_length == 0 ||
	     !params->eap_password || params->eap_passwd_length == 0)) {
		LOG_ERR("Enterprise username and password are required");
		return -EINVAL;
	}

	if (method == ESP_EAP_TYPE_TLS &&
	    (!data->enterprise_creds.client_cert || !data->enterprise_creds.client_key)) {
		LOG_ERR("EAP-TLS requires client certificate and private key");
		return -EINVAL;
	}

	if (params->verify_peer_cert && !data->enterprise_creds.ca_cert) {
		LOG_ERR("Enterprise peer certificate verification requires a CA certificate");
		return -EINVAL;
	}

	err = esp32_wifi_disable_enterprise(data);
	if (err) {
		return err;
	}

	data->enterprise_enabled = true;

	err = esp32_wifi_configure_enterprise_certs(data, params, method);
	if (err) {
		return err;
	}

	err = esp32_wifi_configure_enterprise_identity(params);
	if (err) {
		return err;
	}

	if (method == ESP_EAP_TYPE_TTLS) {
		err = esp_eap_client_set_ttls_phase2_method(ESP_EAP_TTLS_PHASE2_MSCHAPV2);
		if (err != ESP_OK) {
			return esp32_wifi_enterprise_err("Set Enterprise TTLS phase 2 method", err);
		}
	}

	err = esp_eap_client_set_eap_methods(method);
	if (err != ESP_OK) {
		return esp32_wifi_enterprise_err("Set Enterprise EAP method", err);
	}

	err = esp32_wifi_configure_enterprise_authmode(data, params, wifi_config);
	if (err) {
		return err;
	}

	err = esp_wifi_sta_enterprise_enable();
	if (err != ESP_OK) {
		return esp32_wifi_enterprise_err("Enable Enterprise authentication", err);
	}

	return 0;
}

static int esp32_wifi_enterprise_creds(const struct device *dev,
						struct net_if *iface,
						struct wifi_enterprise_creds_params *creds)
{
	ARG_UNUSED(iface);

	struct esp32_wifi_runtime *data = dev->data;
	int ret;

	if (creds == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&esp32_wifi_enterprise_lock, K_FOREVER);

	if (data->enterprise_enabled) {
		if (data->state == ESP32_STA_CONNECTING || data->state == ESP32_STA_CONNECTED ||
		    data->state == ESP32_STA_ROAMING || data->state == ESP32_STA_DISCONNECTING) {
			LOG_ERR("Enterprise connection in use, disconnect first");
			ret = -EBUSY;
			goto out;
		}

		ret = esp32_wifi_disable_enterprise(data);
		if (ret) {
			goto out;
		}
	}

	esp32_wifi_clear_enterprise_creds(data);

	ret = esp32_wifi_copy_enterprise_cred(&data->enterprise_creds.ca_cert,
					      &data->enterprise_creds.ca_cert_len,
					      creds->ca_cert, creds->ca_cert_len);
	if (ret) {
		goto cleanup;
	}

	ret = esp32_wifi_copy_enterprise_cred(&data->enterprise_creds.client_cert,
					      &data->enterprise_creds.client_cert_len,
					      creds->client_cert, creds->client_cert_len);
	if (ret) {
		goto cleanup;
	}

	ret = esp32_wifi_copy_enterprise_cred(&data->enterprise_creds.client_key,
					      &data->enterprise_creds.client_key_len,
					      creds->client_key, creds->client_key_len);
	if (ret) {
		goto cleanup;
	}

	goto out;

cleanup:
	esp32_wifi_clear_enterprise_creds(data);
out:
	k_mutex_unlock(&esp32_wifi_enterprise_lock);
	return ret;
}
#endif /* CONFIG_ESP32_WIFI_ENTERPRISE */

void esp_wifi_event_handler(const char *event_base, int32_t event_id, void *event_data,
			    size_t event_data_size, uint32_t ticks_to_wait)
{
#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
	struct net_if *iface_ap = esp32_wifi_iface_ap;
	struct esp32_wifi_runtime *ap_data = &esp32_ap_sta_data;
#else
	struct net_if *iface_ap = esp32_wifi_iface;
	struct esp32_wifi_runtime *ap_data = &esp32_data;
#endif
	uint32_t seq;

	if (event_base == ESP32_WIFI_INTERNAL_EVENT) {
		memcpy(&seq, event_data, sizeof(seq));
		if (event_id >= ESP32_WIFI_EVENT_CONNECT_RETRY &&
		    seq != (uint32_t)atomic_get(&esp32_data.connect_seq)) {
			return;
		}
#if defined(CONFIG_WIFI_ESP32_MESH)
		/* The mesh stack owns the station link and reconnects on its own. */
		if (event_id >= ESP32_WIFI_EVENT_CONNECT_RETRY && esp_wifi_mesh_is_active()) {
			return;
		}
#endif

		switch (event_id) {
#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
		case ESP32_WIFI_EVENT_ROAM_TIMEOUT:
			esp32_wifi_handle_roam_timeout();
			break;
#endif
#if defined(CONFIG_ESP32_WIFI_SIGNAL_CHANGE_EVENT)
		case ESP32_WIFI_EVENT_RSSI_RECOVER:
			esp32_wifi_handle_rssi_recover();
			break;
#endif
		case ESP32_WIFI_EVENT_AP_CONFIG_BEGIN:
			ap_data->ap_config_busy = true;
			break;
		case ESP32_WIFI_EVENT_AP_CONFIG_DONE:
			ap_data->ap_config_busy = false;
			if (ap_data->ap_running) {
				wifi_mgmt_raise_ap_enable_result_event(iface_ap,
								       WIFI_STATUS_AP_SUCCESS);
			}
			break;
		case ESP32_WIFI_EVENT_AP_CONFIG_FAILED:
			ap_data->ap_config_busy = false;
			break;
		case ESP32_WIFI_EVENT_CONNECT_RETRY:
			esp32_wifi_handle_connect_retry();
			break;
		case ESP32_WIFI_EVENT_CONNECT_TIMEOUT:
			esp32_wifi_handle_connect_timeout();
			break;
		case ESP32_WIFI_EVENT_CONNECT_CANCEL:
			esp32_wifi_handle_connect_cancel();
			break;
#if defined(ESP32_WIFI_LINK_HOLD)
		case ESP32_WIFI_EVENT_LINK_HOLD_TIMEOUT:
			esp32_wifi_handle_link_hold_timeout();
			break;
#endif
		default:
			break;
		}
		return;
	}

	LOG_DBG("Wi-Fi event: %d", event_id);
	switch (event_id) {
	case WIFI_EVENT_STA_START:
		esp32_data.state = ESP32_STA_STARTED;
		k_sem_give(&esp32_sta_started_sem);
		break;
	case WIFI_EVENT_STA_STOP:
		if (esp32_data.state == ESP32_STA_DISCONNECTING) {
			esp32_wifi_connect_abort_done(ESP32_STA_STOPPED);
		} else if (esp32_data.state == ESP32_STA_CONNECTING) {
			esp32_wifi_connect_end();
			esp32_data.state = ESP32_STA_STOPPED;
			if (!esp32_data.connect_auto) {
				wifi_mgmt_raise_connect_result_event(esp32_wifi_iface,
								     WIFI_STATUS_CONN_FAIL);
			} else if (esp32_wifi_link_hold_release()) {
				wifi_mgmt_raise_disconnect_result_event(
					esp32_wifi_iface, WIFI_REASON_DISCONN_UNSPECIFIED);
			}
		} else {
			esp32_data.state = ESP32_STA_STOPPED;
		}
#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
		(void)k_work_cancel_delayable(&esp32_data.roam_timeout_work);
#endif
#if defined(CONFIG_ESP32_WIFI_SIGNAL_CHANGE_EVENT)
		(void)k_work_cancel_delayable(&esp32_data.rssi_recover_work);
#endif
#if defined(CONFIG_WIFI_ESP32_MESH)
		if (esp_wifi_mesh_is_active()) {
			break;
		}
#endif
		net_if_dormant_on(esp32_wifi_iface);
		break;
	case WIFI_EVENT_STA_CONNECTED:
		esp_wifi_handle_sta_connect_event(event_data);
		break;
	case WIFI_EVENT_STA_DISCONNECTED:
		esp_wifi_handle_sta_disconnect_event(event_data);
		break;
#if defined(CONFIG_ESP32_WIFI_SIGNAL_CHANGE_EVENT)
	case WIFI_EVENT_STA_BSS_RSSI_LOW:
		esp_wifi_handle_sta_bss_rssi_low_event(event_data);
		break;
#endif
	case WIFI_EVENT_SCAN_DONE:
		scan_done_handler(event_data);
		break;
	case WIFI_EVENT_AP_START:
		ap_data->state = ESP32_AP_STARTED;
		ap_data->ap_running = true;
#if defined(CONFIG_WIFI_ESP32_MESH)
		if (esp_wifi_mesh_is_active()) {
			break;
		}
#endif
		net_if_dormant_off(iface_ap);
		if (!ap_data->ap_config_busy) {
			wifi_mgmt_raise_ap_enable_result_event(iface_ap, WIFI_STATUS_AP_SUCCESS);
		}
		break;
	case WIFI_EVENT_AP_STOP:
		ap_data->state = ESP32_AP_STOPPED;
		ap_data->ap_running = false;
#if defined(CONFIG_WIFI_ESP32_MESH)
		if (esp_wifi_mesh_is_active()) {
			break;
		}
#endif
		net_if_dormant_on(iface_ap);
		if (!ap_data->ap_config_busy) {
			wifi_mgmt_raise_ap_disable_result_event(iface_ap, WIFI_STATUS_AP_SUCCESS);
		}
		break;
	case WIFI_EVENT_AP_STACONNECTED:
		ap_data->state = ESP32_AP_CONNECTED;
#if defined(CONFIG_WIFI_ESP32_MESH)
		if (esp_wifi_mesh_is_active()) {
			break;
		}
#endif
		esp_wifi_handle_ap_connect_event(event_data);
		break;
	case WIFI_EVENT_AP_STADISCONNECTED:
		ap_data->state = ESP32_AP_DISCONNECTED;
#if defined(CONFIG_WIFI_ESP32_MESH)
		if (esp_wifi_mesh_is_active()) {
			break;
		}
#endif
		esp_wifi_handle_ap_disconnect_event(event_data);
		break;
	default:
		break;
	}
}

/*
 * Dispatch library-posted events on this dedicated task so a handler runs on
 * its own stack and cannot stall or overrun the Wi-Fi library task. A single
 * queue drained by one task preserves event order.
 */
static void esp32_wifi_event_task(void *p1, void *p2, void *p3)
{
	struct esp32_wifi_event evt;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		k_msgq_get(&esp32_wifi_event_msgq, &evt, K_FOREVER);

		esp_wifi_event_handler(evt.base, evt.id, evt.data_size ? evt.data : NULL,
				       evt.data_size, 0);

#if defined(CONFIG_WIFI_ESP32_MESH)
		if (evt.base != ESP32_WIFI_INTERNAL_EVENT) {
			esp_wifi_mesh_dispatch_event(evt.base, evt.id,
						     evt.data_size ? evt.data : NULL);
		}
#endif
	}
}

K_KERNEL_THREAD_DEFINE(esp32_wifi_event_tid, CONFIG_ESP32_WIFI_EVENT_TASK_STACK_SIZE,
		       esp32_wifi_event_task, NULL, NULL, NULL,
		       CONFIG_ESP32_WIFI_EVENT_TASK_PRIORITY, 0, 0);

/*
 * Entry point the Wi-Fi and mesh libraries post events through, and the only
 * esp_event_post() in a Zephyr build since components/esp_event is not compiled
 * here. Pulling in a subsystem that expects the real event loop (esp_netif,
 * coex) would collide with this and need the upstream loop instead.
 *
 * Copy the payload, which is only valid for this call, and queue it for the
 * event task.
 */
esp_err_t esp_event_post(esp_event_base_t event_base, int32_t event_id, const void *event_data,
			 size_t event_data_size, uint32_t ticks_to_wait)
{
	struct esp32_wifi_event evt = {
		.base = event_base,
		.id = event_id,
		.data_size = 0,
	};
	k_timeout_t timeout = K_NO_WAIT;

#if defined(CONFIG_ESP32_WIFI_RRM_SUPPORT)
	/* The driver does not request neighbor reports, but an access point can
	 * send one unsolicited. It is larger than the payload buffer, so drop it
	 * here rather than let the size check below log it as a lost event.
	 */
	if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_NEIGHBOR_REP) {
		LOG_DBG("Neighbor report received (%zu bytes)", event_data_size);
		return ESP_OK;
	}
#endif

	/*
	 * Honor the timeout the caller asked for: the libraries post either
	 * without waiting or, for the few events they must not lose, waiting
	 * indefinitely. The event task drains this queue, so a post from that
	 * task never waits, otherwise it would block on itself.
	 */
	if (ticks_to_wait != 0 && k_current_get() != esp32_wifi_event_tid) {
		timeout = (ticks_to_wait == UINT32_MAX) ? K_FOREVER : K_TICKS(ticks_to_wait);
	}

	if (event_data != NULL && event_data_size > 0) {
		/*
		 * Reject rather than deliver a payload-less copy: a handler
		 * registered for an event that always carries data would
		 * otherwise be invoked with event_data == NULL. Every event the
		 * driver and the mesh stack consume fits well inside the buffer
		 * (the largest is 48 bytes), so this only rejects events nothing
		 * here handles, such as the WPS enrollee credentials or a DPP
		 * configuration object, which are far too large to copy inline.
		 */
		if (event_data_size > sizeof(evt.data)) {
			LOG_ERR("event %d payload %zu exceeds %zu, event dropped", event_id,
				event_data_size, sizeof(evt.data));
			return ESP_FAIL;
		}

		memcpy(evt.data, event_data, event_data_size);
		evt.data_size = event_data_size;
	}

	/*
	 * A caller that did not ask to wait has its event dropped when the queue
	 * is full, which is what the events able to fill it suit: softAP client
	 * churn and mesh routing updates, superseded by the next event or a
	 * re-parent. Losing a station or softAP transition leaves the driver
	 * state stale until the next one, so the depth is sized well above such
	 * a burst; see CONFIG_ESP32_WIFI_EVENT_QUEUE_SIZE.
	 */
	if (k_msgq_put(&esp32_wifi_event_msgq, &evt, timeout) != 0) {
		LOG_ERR("event queue full, event %d dropped (state may desync)", event_id);
		return ESP_FAIL;
	}

	return ESP_OK;
}

static K_MUTEX_DEFINE(esp32_wifi_conn_lock);

static int esp32_wifi_disconnect(const struct device *dev __unused,
				 struct net_if *iface __maybe_unused)
{
	bool disconnect_requested;

#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
	if (iface == esp32_wifi_iface_ap) {
		return -ENOTSUP;
	}
#endif

#if defined(CONFIG_WIFI_ESP32_MESH)
	/* The mesh stack owns the station link while it runs. */
	if (esp_wifi_mesh_is_active()) {
		LOG_WRN("disconnect rejected: mesh owns the Wi-Fi interface");
		return -EBUSY;
	}
#endif

	(void)k_mutex_lock(&esp32_wifi_conn_lock, K_FOREVER);
	disconnect_requested = esp32_data.disconnect_requested;
	esp32_data.disconnect_requested = true;

	if (esp32_data.state == ESP32_STA_CONNECTING || esp32_data.state == ESP32_STA_CONNECTED ||
	    esp32_data.state == ESP32_STA_ROAMING) {
		if (esp32_wifi_post_internal_event(ESP32_WIFI_EVENT_CONNECT_CANCEL) != 0) {
			esp32_data.disconnect_requested = disconnect_requested;
			(void)k_mutex_unlock(&esp32_wifi_conn_lock);
			return -EAGAIN;
		}
	} else if (esp_wifi_disconnect() != ESP_OK) {
		LOG_INF("Failed to disconnect from hotspot");
		esp32_data.disconnect_requested = disconnect_requested;
		(void)k_mutex_unlock(&esp32_wifi_conn_lock);
		return -EAGAIN;
	}

	(void)k_mutex_unlock(&esp32_wifi_conn_lock);

#if defined(CONFIG_ESP32_WIFI_SIGNAL_CHANGE_EVENT)
	(void)k_work_cancel_delayable(&esp32_data.rssi_recover_work);
#endif

	return 0;
}

static void esp32_wifi_set_bssid(wifi_config_t *wifi_config,
				 struct wifi_connect_req_params *params)
{
	if (params->bssid[0] != 0 || params->bssid[1] != 0 || params->bssid[2] != 0 ||
	    params->bssid[3] != 0 || params->bssid[4] != 0 || params->bssid[5] != 0) {

		memcpy(wifi_config->sta.bssid, params->bssid, sizeof(params->bssid));
		wifi_config->sta.bssid_set = true;
	}
}

static void esp32_wifi_set_channel(struct esp32_wifi_runtime *data,
				   wifi_config_t *wifi_config,
				   struct wifi_connect_req_params *params)
{
	if (params->channel == WIFI_CHANNEL_ANY) {
		wifi_config->sta.channel = 0U;
		data->status.channel = 0U;
	} else {
		wifi_config->sta.channel = params->channel;
		data->status.channel = params->channel;
	}
}

static int esp32_wifi_connect_locked(struct net_if *iface, struct wifi_connect_req_params *params)
{
	struct k_work_sync sync;
	struct esp32_wifi_runtime *data = esp32_wifi_data_get(iface);
	wifi_mode_t mode;
	int ret;

#if defined(CONFIG_WIFI_ESP32_MESH)
	/* The mesh stack owns the station link while it runs. */
	if (esp_wifi_mesh_is_active()) {
		LOG_WRN("connect rejected: mesh owns the Wi-Fi interface");
		wifi_mgmt_raise_connect_result_event(iface, WIFI_STATUS_CONN_FAIL);
		return -EBUSY;
	}
#endif

	if (data->state == ESP32_STA_DISCONNECTING) {
		return -EBUSY;
	}

	if (data->state == ESP32_STA_CONNECTING || data->state == ESP32_STA_CONNECTED ||
	    data->state == ESP32_STA_ROAMING) {
		wifi_mgmt_raise_connect_result_event(iface, WIFI_STATUS_CONN_FAIL);
		return -EALREADY;
	}

	ret = esp_wifi_get_mode(&mode);
	if (ret) {
		LOG_ERR("Failed to get Wi-Fi mode (%d)", ret);
		return -EAGAIN;
	}

	if (IS_ENABLED(CONFIG_ESP32_WIFI_AP_STA_MODE) &&
	    (mode == ESP32_WIFI_MODE_AP || mode == ESP32_WIFI_MODE_APSTA)) {
		ret = esp_wifi_set_mode(ESP32_WIFI_MODE_APSTA);
	} else {
		ret = esp_wifi_set_mode(ESP32_WIFI_MODE_STA);
	}

	if (ret) {
		LOG_ERR("Failed to set Wi-Fi mode (%d)", ret);
		return -EAGAIN;
	}

	k_sem_reset(&esp32_sta_started_sem);

	ret = esp32_wifi_start();
	if (ret) {
		LOG_ERR("Failed to start Wi-Fi driver (%d)", ret);
		return -EAGAIN;
	}

	if (data->state != ESP32_STA_STARTED) {
		(void)k_sem_take(&esp32_sta_started_sem,
				 K_MSEC(CONFIG_ESP32_WIFI_STA_START_TIMEOUT));

		if (data->state != ESP32_STA_STARTED) {
			LOG_ERR("Wi-Fi not in station mode");
			wifi_mgmt_raise_connect_result_event(iface, WIFI_STATUS_CONN_FAIL);
			return -EIO;
		}
	}

	(void)k_work_cancel_delayable_sync(&esp32_data.connect_retry_work, &sync);
	(void)k_work_cancel_delayable_sync(&esp32_data.connect_timeout_work, &sync);
	esp32_wifi_connect_end();
	atomic_inc(&esp32_data.connect_seq);
	esp32_data.connect_failures = 0;
	esp32_data.connect_no_ap = false;
	esp32_data.connect_in_backoff = false;
	esp32_data.connect_auto = false;
	esp32_data.connect_retry_short = (params->timeout == 0);
	esp32_data.connect_reason = 0U;
	esp32_data.disconnect_requested = false;

	/* Ends any transition still in flight, so a stalled one cannot skip the
	 * address configuration of this connect.
	 */
	data->state = ESP32_STA_CONNECTING;
#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
	(void)k_work_cancel_delayable(&data->roam_timeout_work);
#endif
#if defined(CONFIG_ESP32_WIFI_SIGNAL_CHANGE_EVENT)
	(void)k_work_cancel_delayable(&data->rssi_recover_work);
#endif

	memcpy(data->status.ssid, params->ssid, params->ssid_length);
	data->status.ssid[params->ssid_length] = '\0';

	wifi_config_t wifi_config;

	memset(&wifi_config, 0, sizeof(wifi_config_t));

	memcpy(wifi_config.sta.ssid, params->ssid, params->ssid_length);
	wifi_config.sta.ssid[params->ssid_length] = '\0';

#if defined(CONFIG_ESP32_WIFI_ENTERPRISE)
	if (!esp32_wifi_is_enterprise_security(params->security)) {
		k_mutex_lock(&esp32_wifi_enterprise_lock, K_FOREVER);
		ret = esp32_wifi_disable_enterprise(data);
		k_mutex_unlock(&esp32_wifi_enterprise_lock);
		if (ret) {
			data->state = ESP32_STA_STARTED;
			return ret;
		}
	}
#endif

	switch (params->security) {
	case WIFI_SECURITY_TYPE_NONE:
		wifi_config.sta.threshold.authmode = WIFI_AUTH_OPEN;
		data->status.security = WIFI_AUTH_OPEN;
		wifi_config.sta.pmf_cfg.required = false;
		break;
#if defined(CONFIG_ESP32_WIFI_ENABLE_WPA3_OWE_STA)
	case WIFI_SECURITY_TYPE_OWE:
		memset(wifi_config.sta.password, 0, sizeof(wifi_config.sta.password));
		wifi_config.sta.owe_enabled = 1;
		wifi_config.sta.threshold.authmode = WIFI_AUTH_OWE;
		wifi_config.sta.pmf_cfg.capable = (params->mfp != WIFI_MFP_DISABLE);
		wifi_config.sta.pmf_cfg.required = (params->mfp == WIFI_MFP_REQUIRED);
		data->status.security = WIFI_AUTH_OWE;
		break;
#endif
	case WIFI_SECURITY_TYPE_PSK:
	case WIFI_SECURITY_TYPE_PSK_SHA256:
		memcpy(wifi_config.sta.password, params->psk, params->psk_length);
		wifi_config.sta.password[params->psk_length] = '\0';
		wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
		wifi_config.sta.pmf_cfg.capable = true;
		wifi_config.sta.pmf_cfg.required = false;
		data->status.security = WIFI_AUTH_WPA2_PSK;
		break;
	case WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL:
		memcpy(wifi_config.sta.password, params->psk, params->psk_length);
		wifi_config.sta.password[params->psk_length] = '\0';
		wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
		wifi_config.sta.pmf_cfg.capable = true;
		wifi_config.sta.pmf_cfg.required = false;
		data->status.security = WIFI_AUTH_WPA2_PSK;
		break;
	case WIFI_SECURITY_TYPE_SAE:
	case WIFI_SECURITY_TYPE_SAE_H2E:
	case WIFI_SECURITY_TYPE_SAE_AUTO:
#if defined(CONFIG_ESP32_WIFI_ENABLE_WPA3_SAE)
		if (params->sae_password) {
			memcpy(wifi_config.sta.password, params->sae_password,
			       params->sae_password_length);
			wifi_config.sta.password[params->sae_password_length] = '\0';
		} else {
			memcpy(wifi_config.sta.password, params->psk, params->psk_length);
			wifi_config.sta.password[params->psk_length] = '\0';
		}
		data->status.security = WIFI_AUTH_WPA3_PSK;
		wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA3_PSK;
		wifi_config.sta.pmf_cfg.capable = true;
		wifi_config.sta.pmf_cfg.required = true;
		if (params->security == WIFI_SECURITY_TYPE_SAE_H2E) {
			wifi_config.sta.sae_pwe_h2e = WPA3_SAE_PWE_HASH_TO_ELEMENT;
		} else if (params->security == WIFI_SECURITY_TYPE_SAE) {
			wifi_config.sta.sae_pwe_h2e = WPA3_SAE_PWE_HUNT_AND_PECK;
		} else {
			wifi_config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
		}
		break;
#else
		LOG_ERR("WPA3 not supported for STA mode. Enable "
			"CONFIG_ESP32_WIFI_ENABLE_WPA3_SAE");
		data->state = ESP32_STA_STARTED;
		return -EINVAL;
#endif /* CONFIG_ESP32_WIFI_ENABLE_WPA3_SAE */
	case WIFI_SECURITY_TYPE_EAP_TLS:
	case WIFI_SECURITY_TYPE_EAP_PEAP_MSCHAPV2:
	case WIFI_SECURITY_TYPE_EAP_PEAP_GTC:
	case WIFI_SECURITY_TYPE_EAP_TTLS_MSCHAPV2:
	case WIFI_SECURITY_TYPE_EAP_PEAP_TLS:
#if defined(CONFIG_ESP32_WIFI_ENTERPRISE)
		k_mutex_lock(&esp32_wifi_enterprise_lock, K_FOREVER);
		ret = esp32_wifi_configure_enterprise(data, params, &wifi_config);
		k_mutex_unlock(&esp32_wifi_enterprise_lock);
		if (ret) {
			data->state = ESP32_STA_STARTED;
			return ret;
		}
		break;
#else
		LOG_ERR("WPA Enterprise not supported for STA mode. Enable "
			"CONFIG_ESP32_WIFI_ENTERPRISE");
		data->state = ESP32_STA_STARTED;
		return -EINVAL;
#endif /* CONFIG_ESP32_WIFI_ENTERPRISE */
	default:
		LOG_ERR("Authentication method not supported");
		data->state = ESP32_STA_STARTED;
		return -EIO;
	}

#if defined(CONFIG_ESP32_WIFI_STA_SCAN_ALL)
	wifi_config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
	wifi_config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
#endif

	esp32_wifi_set_bssid(&wifi_config, params);
	esp32_wifi_set_channel(data, &wifi_config, params);

	/* Carried in the association request, so set before connecting: an AP
	 * checks these bits before it answers 11k/11v requests.
	 */
#if defined(CONFIG_ESP32_WIFI_RRM_SUPPORT)
	wifi_config.sta.rm_enabled = data->enable_11k;
#endif
#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
	/* The library drops a requested BSSID and channel once BSS transition is
	 * advertised. The explicit request wins: leave the capability out rather
	 * than silently ignore what was asked for.
	 */
	if (wifi_config.sta.bssid_set || wifi_config.sta.channel != 0U) {
		LOG_INF("BSS transition not advertised: connection pins a BSSID or channel");
	} else {
		wifi_config.sta.btm_enabled = 1;
		if (IS_ENABLED(CONFIG_ESP32_WIFI_MBO_SUPPORT)) {
			wifi_config.sta.mbo_enabled = 1;
		}
	}
#endif
#if defined(CONFIG_ESP32_WIFI_11R_SUPPORT)
	wifi_config.sta.ft_enabled = params->ft_used;
#endif

	ret = esp_wifi_set_config(ESP_IF_WIFI_STA, &wifi_config);
	if (ret) {
		LOG_ERR("Failed to set Wi-Fi configuration (%d)", ret);
		data->state = ESP32_STA_STARTED;
		return -EINVAL;
	}

	ret = esp_wifi_connect();
	if (ret) {
		LOG_ERR("Failed to connect to Wi-Fi access point (%d)", ret);
		data->state = ESP32_STA_STARTED;
		return -EAGAIN;
	}

	if (params->timeout > 0) {
		(void)k_work_reschedule(&esp32_data.connect_timeout_work,
					K_SECONDS(params->timeout));
	}

	return 0;
}

static int esp32_wifi_connect(const struct device *dev __unused, struct net_if *iface,
			      struct wifi_connect_req_params *params)
{
	int ret;

	(void)k_mutex_lock(&esp32_wifi_conn_lock, K_FOREVER);
	ret = esp32_wifi_connect_locked(iface, params);
	(void)k_mutex_unlock(&esp32_wifi_conn_lock);

	return ret;
}

static int esp32_wifi_scan(const struct device *dev __unused,
			   struct net_if *iface,
			   struct wifi_scan_params *params,
			   scan_result_cb_t cb)
{
	/*
	 * Scanning always runs on the station and scan_done_handler() reads
	 * esp32_data, so track the callback there regardless of which
	 * interface the request arrived on, and remember that interface so
	 * the results are reported to the requester.
	 */
	struct esp32_wifi_runtime *data = &esp32_data;
	int ret = 0;

#if defined(CONFIG_WIFI_ESP32_MESH)
	/* The mesh stack scans on its own while it runs. */
	if (esp_wifi_mesh_is_active()) {
		LOG_WRN("scan rejected: mesh owns the Wi-Fi interface");
		return -EBUSY;
	}
#endif

	if (data->scan_cb != NULL) {
		LOG_INF("Scan callback in progress");
		return -EINPROGRESS;
	}

	data->scan_cb = cb;
	data->scan_iface = iface;

	wifi_scan_config_t scan_config = { 0 };

	if (params) {
		/* The enum values are same, so, no conversion needed */
		scan_config.scan_type = params->scan_type;
	}

#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
	wifi_mode_t mode;

	esp_wifi_get_mode(&mode);
	if (mode == ESP32_WIFI_MODE_AP || mode == ESP32_WIFI_MODE_APSTA) {
		ret = esp_wifi_set_mode(ESP32_WIFI_MODE_APSTA);
	} else {
		ret = esp_wifi_set_mode(ESP32_WIFI_MODE_STA);
	}
#else
	ret = esp_wifi_set_mode(ESP32_WIFI_MODE_STA);
#endif

	if (ret) {
		LOG_ERR("Failed to set Wi-Fi mode (%d)", ret);
		data->scan_cb = NULL;
		return -EINVAL;
	}

	ret = esp32_wifi_start();
	if (ret) {
		LOG_ERR("Failed to start Wi-Fi driver (%d)", ret);
		data->scan_cb = NULL;
		return -EAGAIN;
	}

	ret = esp_wifi_scan_start(&scan_config, false);
	if (ret != ESP_OK) {
		LOG_ERR("Failed to start Wi-Fi scanning (%d)", ret);
		data->scan_cb = NULL;
		return -EAGAIN;
	}

	return 0;
};

static int esp32_wifi_ap_enable(const struct device *dev __unused, struct net_if *iface,
				struct wifi_connect_req_params *params)
{
	struct esp32_wifi_runtime *data = esp32_wifi_data_get(iface);
	esp_err_t err = 0;
	int ret = 0;
	bool marked;

#if defined(CONFIG_WIFI_ESP32_MESH)
	/* The mesh stack owns the softAP interface while it runs. */
	if (esp_wifi_mesh_is_active()) {
		LOG_WRN("ap_enable rejected: mesh owns the Wi-Fi interface");
		return -EBUSY;
	}
#endif

	/* Build Wi-Fi configuration for AP mode */
	wifi_config_t wifi_config = {
		.ap = {
			.max_connection = 5,
			.channel = params->channel == WIFI_CHANNEL_ANY ?
				0 : params->channel,
		},
	};

	memcpy(data->status.ssid, params->ssid, params->ssid_length);
	data->status.ssid[params->ssid_length] = '\0';

	strncpy((char *) wifi_config.ap.ssid, params->ssid, params->ssid_length);
	wifi_config.ap.ssid_len = params->ssid_length;

	switch (params->security) {
	case WIFI_SECURITY_TYPE_NONE:
		memset(wifi_config.ap.password, 0, sizeof(wifi_config.ap.password));
		wifi_config.ap.authmode = WIFI_AUTH_OPEN;
		data->status.security = WIFI_AUTH_OPEN;
		wifi_config.ap.pmf_cfg.required = false;
		break;
	case WIFI_SECURITY_TYPE_PSK:
		strncpy((char *) wifi_config.ap.password, params->psk, params->psk_length);
		wifi_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
		data->status.security = WIFI_AUTH_WPA2_PSK;
		wifi_config.ap.pmf_cfg.capable = true;
		wifi_config.ap.pmf_cfg.required = false;
		break;
	case WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL:
#if defined(CONFIG_ESP32_WIFI_SOFTAP_SAE_SUPPORT)
		strncpy((char *) wifi_config.ap.password, params->psk, params->psk_length);
		wifi_config.ap.authmode = WIFI_AUTH_WPA2_WPA3_PSK;
		data->status.security = WIFI_AUTH_WPA2_WPA3_PSK;
		wifi_config.ap.pmf_cfg.capable = true;
		wifi_config.ap.pmf_cfg.required = false;
		wifi_config.ap.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
		break;
#else
		LOG_ERR("WPA2/WPA3 transition mode not supported for AP. Enable "
			"CONFIG_ESP32_WIFI_SOFTAP_SAE_SUPPORT");
		return -EINVAL;
#endif /* CONFIG_ESP32_WIFI_SOFTAP_SAE_SUPPORT */
	case WIFI_SECURITY_TYPE_SAE:
	case WIFI_SECURITY_TYPE_SAE_H2E:
	case WIFI_SECURITY_TYPE_SAE_AUTO:
#if defined(CONFIG_ESP32_WIFI_SOFTAP_SAE_SUPPORT)
		if (params->sae_password) {
			strncpy((char *)wifi_config.ap.password, params->sae_password,
				params->sae_password_length);
		} else {
			strncpy((char *)wifi_config.ap.password, params->psk, params->psk_length);
		}
		wifi_config.ap.authmode = WIFI_AUTH_WPA3_PSK;
		data->status.security = WIFI_AUTH_WPA3_PSK;
		wifi_config.ap.pmf_cfg.capable = true;
		wifi_config.ap.pmf_cfg.required = true;
		if (params->security == WIFI_SECURITY_TYPE_SAE_H2E) {
			wifi_config.ap.sae_pwe_h2e = WPA3_SAE_PWE_HASH_TO_ELEMENT;
		} else if (params->security == WIFI_SECURITY_TYPE_SAE) {
			wifi_config.ap.sae_pwe_h2e = WPA3_SAE_PWE_HUNT_AND_PECK;
		} else {
			wifi_config.ap.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
		}
		break;
#else
		LOG_ERR("WPA3 not supported for AP mode. Enable "
			"CONFIG_ESP32_WIFI_SOFTAP_SAE_SUPPORT");
		return -EINVAL;
#endif
	case WIFI_SECURITY_TYPE_OWE:
		LOG_ERR("OWE is not supported in AP mode");
		return -ENOTSUP;
	default:
		LOG_ERR("Authentication method not supported");
		return -EINVAL;
	}

	/* Start Wi-Fi in AP mode with configuration built above */
	wifi_mode_t mode;

	/* The mode and configuration changes below restart the softAP, so its
	 * start and stop events are reported once for the whole sequence.
	 */
	(void)k_mutex_lock(&esp32_wifi_ap_lock, K_FOREVER);
	marked =
		(k_current_get() != esp32_wifi_event_tid) &&
		(esp32_wifi_post_ap_config_event(ESP32_WIFI_EVENT_AP_CONFIG_BEGIN, K_NO_WAIT) == 0);

	err = esp_wifi_get_mode(&mode);
	if (IS_ENABLED(CONFIG_ESP32_WIFI_AP_STA_MODE) &&
	    (mode == ESP32_WIFI_MODE_STA || mode == ESP32_WIFI_MODE_APSTA)) {
		err |= esp_wifi_set_mode(ESP32_WIFI_MODE_APSTA);
	} else {
		err |= esp_wifi_set_mode(ESP32_WIFI_MODE_AP);
	}
	if (err) {
		LOG_ERR("Failed to set Wi-Fi mode (%d)", err);
		ret = -EINVAL;
		goto out;
	}

	err = esp_wifi_set_config(ESP_IF_WIFI_AP, &wifi_config);
	if (err) {
		LOG_ERR("Failed to set Wi-Fi configuration (%d)", err);
		(void)esp_wifi_set_mode(mode);
		ret = -EINVAL;
		goto out;
	}

	err = esp32_wifi_start();
	if (err) {
		LOG_ERR("Failed to enable Wi-Fi AP mode");
		ret = -EAGAIN;
		goto out;
	}

	/*
	 * Update interface link address to AP MAC.
	 * In AP-only mode (without CONFIG_ESP32_WIFI_AP_STA_MODE), the interface
	 * is initialized with STA MAC but operates with AP MAC. Some clients
	 * correctly address frames to AP MAC, which would be dropped without
	 * this update. See: https://github.com/zephyrproject-rtos/zephyr/issues/101761
	 */
#if !defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
	esp_read_mac(esp32_data.mac_addr, ESP_MAC_WIFI_SOFTAP);
	net_if_carrier_off(esp32_wifi_iface);
	net_if_set_link_addr(esp32_wifi_iface, esp32_data.mac_addr, NET_ETH_ADDR_LEN,
			     NET_LINK_ETHERNET);
	net_if_carrier_on(esp32_wifi_iface);
#endif

out:
	if (marked) {
		(void)esp32_wifi_post_ap_config_event(ret == 0 ? ESP32_WIFI_EVENT_AP_CONFIG_DONE
							       : ESP32_WIFI_EVENT_AP_CONFIG_FAILED,
						      K_FOREVER);
	}
	(void)k_mutex_unlock(&esp32_wifi_ap_lock);

	return ret;
};

static int esp32_wifi_ap_disable(const struct device *dev __unused, struct net_if *iface __unused)
{
	int err = 0;
	wifi_mode_t mode;

#if defined(CONFIG_WIFI_ESP32_MESH)
	/* The mesh stack owns the softAP interface while it runs. */
	if (esp_wifi_mesh_is_active()) {
		LOG_WRN("ap_disable rejected: mesh owns the Wi-Fi interface");
		return -EBUSY;
	}
#endif

	(void)k_mutex_lock(&esp32_wifi_ap_lock, K_FOREVER);
	esp_wifi_get_mode(&mode);
	if (mode == ESP32_WIFI_MODE_APSTA) {
		err = esp_wifi_set_mode(ESP32_WIFI_MODE_STA);
		err |= esp32_wifi_start();
	} else {
		err = esp_wifi_stop();
	}
	(void)k_mutex_unlock(&esp32_wifi_ap_lock);
	if (err) {
		LOG_ERR("Failed to disable Wi-Fi AP mode: (%d)", err);
		return -EAGAIN;
	}

	/* Restore interface link address to STA MAC when AP mode is disabled */
#if !defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
	esp_read_mac(esp32_data.mac_addr, ESP_MAC_WIFI_STA);
	net_if_carrier_off(esp32_wifi_iface);
	net_if_set_link_addr(esp32_wifi_iface, esp32_data.mac_addr, NET_ETH_ADDR_LEN,
			     NET_LINK_ETHERNET);
	net_if_carrier_on(esp32_wifi_iface);
#endif

	return 0;
};

static int esp32_wifi_status(const struct device *dev __unused,
			     struct net_if *iface,
			     struct wifi_iface_status *status)
{
	struct esp32_wifi_runtime *data = esp32_wifi_data_get(iface);
	wifi_mode_t mode;
	wifi_config_t conf;
	wifi_ap_record_t ap_info;

	switch (data->state) {
	case ESP32_STA_STOPPED:
	case ESP32_AP_STOPPED:
		status->state = WIFI_STATE_INACTIVE;
		break;
	case ESP32_STA_STARTED:
	case ESP32_STA_DISCONNECTING:
	case ESP32_AP_DISCONNECTED:
		status->state = WIFI_STATE_DISCONNECTED;
		break;
	case ESP32_STA_CONNECTING:
		status->state = WIFI_STATE_SCANNING;
		break;
	case ESP32_STA_ROAMING:
		status->state = WIFI_STATE_ASSOCIATING;
		break;
	case ESP32_STA_CONNECTED:
	case ESP32_AP_CONNECTED:
		status->state = WIFI_STATE_COMPLETED;
		break;
	default:
		break;
	}

	strncpy(status->ssid, data->status.ssid, WIFI_SSID_MAX_LEN);
	/* Ensure the result is NUL terminated */
	status->ssid[WIFI_SSID_MAX_LEN-1] = '\0';
	/* We know it is NUL terminated, so we can use strlen */
	status->ssid_len = strlen(data->status.ssid);
	/* Derived from the channel below, once the channel is known. */
	status->band = WIFI_FREQ_BAND_UNKNOWN;
	status->link_mode = WIFI_LINK_MODE_UNKNOWN;
	status->mfp = WIFI_MFP_DISABLE;
	status->wpa3_ent_type = WIFI_WPA3_ENTERPRISE_NA;

	if (esp_wifi_get_mode(&mode) == ESP_OK) {
#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
		if (mode == ESP32_WIFI_MODE_APSTA && data == &esp32_data) {
			mode = ESP32_WIFI_MODE_STA;
		} else if (mode == ESP32_WIFI_MODE_APSTA && data == &esp32_ap_sta_data) {
			mode = ESP32_WIFI_MODE_AP;
		}
#endif
		if (mode == ESP32_WIFI_MODE_STA) {
			wifi_phy_mode_t phy_mode;
			esp_err_t err;

			esp_wifi_get_config(ESP_IF_WIFI_STA, &conf);
			esp_wifi_sta_get_ap_info(&ap_info);

			status->iface_mode = WIFI_MODE_INFRA;
			status->channel = ap_info.primary;
			status->band = wifi_utils_chan_to_band(status->channel);
			status->rssi = ap_info.rssi;
			memcpy(status->bssid, ap_info.bssid, WIFI_MAC_ADDR_LEN);

			err = esp_wifi_sta_get_negotiated_phymode(&phy_mode);
			if (err == ESP_OK) {
				if (phy_mode == WIFI_PHY_MODE_11B) {
					status->link_mode = WIFI_1;
				} else if (phy_mode == WIFI_PHY_MODE_11G) {
					status->link_mode = WIFI_3;
				} else if ((phy_mode == WIFI_PHY_MODE_HT20) ||
					   (phy_mode == WIFI_PHY_MODE_HT40)) {
					status->link_mode = WIFI_4;
				} else if (phy_mode == WIFI_PHY_MODE_HE20) {
					status->link_mode = WIFI_6;
				}
			}

			status->beacon_interval = conf.sta.listen_interval;
		} else if (mode == ESP32_WIFI_MODE_AP) {
			esp_wifi_get_config(ESP_IF_WIFI_AP, &conf);
			status->iface_mode = WIFI_MODE_AP;
			status->link_mode = WIFI_LINK_MODE_UNKNOWN;
			status->channel = conf.ap.channel;
			status->band = wifi_utils_chan_to_band(status->channel);
			status->beacon_interval = conf.ap.beacon_interval;

		} else {
			status->iface_mode = WIFI_MODE_UNKNOWN;
			status->link_mode = WIFI_LINK_MODE_UNKNOWN;
			status->channel = 0;
		}
	}

	switch (data->status.security) {
	case WIFI_AUTH_OPEN:
		status->security = WIFI_SECURITY_TYPE_NONE;
		break;
	case WIFI_AUTH_OWE:
		status->security = WIFI_SECURITY_TYPE_OWE;
		break;
	case WIFI_AUTH_WPA2_PSK:
		status->security = WIFI_SECURITY_TYPE_PSK;
		break;
	case WIFI_AUTH_WPA3_PSK:
		status->security = WIFI_SECURITY_TYPE_SAE;
		break;
	case WIFI_AUTH_WPA_WPA2_PSK:
	case WIFI_AUTH_WPA2_WPA3_PSK:
		status->security = WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL;
		break;
	case WIFI_AUTH_DPP:
		status->security = WIFI_SECURITY_TYPE_DPP;
		break;
	case WIFI_AUTH_WPA_ENTERPRISE:
	case WIFI_AUTH_WPA2_ENTERPRISE:
		status->security = WIFI_SECURITY_TYPE_EAP;
		break;
	case WIFI_AUTH_WPA3_ENTERPRISE:
		status->security = WIFI_SECURITY_TYPE_EAP;
		status->wpa3_ent_type = WIFI_WPA3_ENTERPRISE_ONLY;
		break;
	case WIFI_AUTH_WPA2_WPA3_ENTERPRISE:
		status->security = WIFI_SECURITY_TYPE_EAP;
		status->wpa3_ent_type = WIFI_WPA3_ENTERPRISE_NA;
		break;
	case WIFI_AUTH_WPA3_ENT_192:
		status->security = WIFI_SECURITY_TYPE_EAP;
		status->wpa3_ent_type = WIFI_WPA3_ENTERPRISE_SUITEB_192;
		break;
	default:
		status->security = WIFI_SECURITY_TYPE_UNKNOWN;
	}

	return 0;
}

static int esp32_wifi_set_power_save(const struct device *dev __unused,
				     struct net_if *iface __unused,
				     struct wifi_ps_params *params)
{
	wifi_config_t config;
	wifi_mode_t mode;
	esp_err_t rc;

	rc = esp_wifi_get_mode(&mode);
	if (rc != ESP_OK) {
		LOG_ERR("Failed to get Wi-Fi mode, error: %d", rc);
		return -EIO;
	}

	if (mode == ESP32_WIFI_MODE_AP || mode == ESP32_WIFI_MODE_NULL) {
		LOG_ERR("Power save not supported in current Wi-Fi mode: %d", mode);
		return -ENOTSUP;
	}

	if (params->enabled == WIFI_PS_DISABLED) {
		rc = esp_wifi_set_ps(WIFI_PS_NONE);
		if (rc != ESP_OK) {
			LOG_ERR("Failed to disable power save, error: %d", rc);
			return -EIO;
		}
		return 0;
	}

	rc = esp_wifi_get_config(ESP_IF_WIFI_STA, &config);

	if (rc != ESP_OK) {
		LOG_ERR("Failed to get ESP WiFi config, error: %d", rc);
		return -EIO;
	}

	config.sta.listen_interval = params->listen_interval;
	rc = esp_wifi_set_config(ESP_IF_WIFI_STA, &config);

	if (rc != ESP_OK) {
		LOG_ERR("Failed to set ESP WiFi config, error: %d", rc);
		return -EINVAL;
	}

	rc = esp_wifi_set_ps(WIFI_PS_MAX_MODEM);

	if (rc != ESP_OK) {
		LOG_ERR("Failed to set ESP power save max modem mode, error: %d", rc);
		return -EIO;
	}

	return 0;
}

static void esp32_wifi_init(struct net_if *iface)
{
#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
	struct wifi_nm_instance *nm = wifi_nm_get_instance("esp32_wifi_nm");
#endif
	uint8_t *mac_addr;

	net_eth_set_if_type_wifi(iface);

#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
	if (iface == esp32_wifi_iface_ap) {
		esp32_ap_sta_data.state = ESP32_AP_STOPPED;
		mac_addr = esp32_ap_sta_data.mac_addr;

		esp_read_mac(mac_addr, ESP_MAC_WIFI_SOFTAP);
		wifi_nm_register_mgd_type_iface(nm, WIFI_TYPE_SAP, esp32_wifi_iface_ap);

	} else {
#endif
		esp32_data.state = ESP32_STA_STOPPED;
		mac_addr = esp32_data.mac_addr;

		esp_read_mac(mac_addr, ESP_MAC_WIFI_STA);
		esp_wifi_internal_reg_rxcb(ESP_IF_WIFI_STA, eth_esp32_rx);
#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
		wifi_nm_register_mgd_type_iface(nm, WIFI_TYPE_STA, esp32_wifi_iface);
	}
#endif

	/* Assign link local address. */
	net_if_set_link_addr(iface, mac_addr, WIFI_MAC_ADDR_LEN, NET_LINK_ETHERNET);

	ethernet_init(iface);
	net_if_dormant_on(iface);
}

#if defined(CONFIG_NET_STATISTICS_WIFI)
static int esp32_wifi_get_stats(const struct device *dev __unused,
				struct net_if *iface,
				struct net_stats_wifi *stats)
{
	struct esp32_wifi_runtime *data = esp32_wifi_data_get(iface);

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
	stats->overrun_count = data->stats.overrun_count;

	return 0;
}

static int esp32_wifi_reset_stats(const struct device *dev __unused,
				  struct net_if *iface)
{
	struct esp32_wifi_runtime *data = esp32_wifi_data_get(iface);

	memset(&data->stats, 0, sizeof(data->stats));
	data->rx_nobuf_drops = 0;

	return 0;
}
#endif

static int esp32_wifi_pm_action(const struct device *dev, enum pm_device_action action)
{
#if defined(CONFIG_PM)
	int cpu_freq_mhz;
#endif

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		break;

	case PM_DEVICE_ACTION_SUSPEND:
#if defined(SOC_WIFI_HW_TSF)
		if (esp_wifi_internal_is_tsf_active()) {
			/* Reject sleep while TSF is active (timing critical) */
			return -EBUSY;
		}
#endif
#if defined(CONFIG_ESP32_WIFI_ENHANCED_LIGHT_SLEEP)
		if (sleep_modem_wifi_modem_state_skip_light_sleep()) {
			/* Block the system from entering sleep before modem link done */
			return -EBUSY;
		}
#endif
		break;

	case PM_DEVICE_ACTION_TURN_ON:
#if defined(CONFIG_PM)
		/* Register the Wi-Fi modem sleep configuration. Advanced DTIM
		 * sleep (ESP32_WIFI_ENHANCED_LIGHT_SLEEP) and default sleep
		 * timing parameters (PM_SLP_DEFAULT_PARAMS_OPT) are
		 * applied inside when those options are enabled.
		 */
		cpu_freq_mhz = esp_clk_cpu_freq() / MHZ(1);
		sleep_modem_configure(cpu_freq_mhz, cpu_freq_mhz, true);
#endif
		break;

	case PM_DEVICE_ACTION_TURN_OFF:
		break;

	default:
		return -ENOTSUP;
	}

	return 0;
}

#if defined(CONFIG_ESP32_WIFI_STA_POWER_SAVE_NONE)
#define ESP32_WIFI_STA_PS_TYPE WIFI_PS_NONE
#elif defined(CONFIG_ESP32_WIFI_STA_POWER_SAVE_MAX_MODEM)
#define ESP32_WIFI_STA_PS_TYPE WIFI_PS_MAX_MODEM
#else
#define ESP32_WIFI_STA_PS_TYPE WIFI_PS_MIN_MODEM
#endif

#if defined(CONFIG_ESP32_WIFI_RRM_SUPPORT) || defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
/* The management ops are shared with the softAP iface, but 11k/11v describe
 * the station link only.
 */
static inline bool esp32_wifi_is_sta_iface(struct net_if *iface)
{
	return iface == esp32_wifi_iface;
}

#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
/* esp_rrm.h and esp_wnm.h document -1 when the connected AP lacks the
 * capability and -2 when the station is not connected. Anything else is a
 * failure inside the supplicant rather than a statement about the AP.
 */
static int esp32_wifi_supplicant_err(int ret)
{
	switch (ret) {
	case -1:
		return -ENOTSUP;
	case -2:
		return -ENOTCONN;
	default:
		return -EIO;
	}
}
#endif /* CONFIG_ESP32_WIFI_WNM_SUPPORT */
#endif /* CONFIG_ESP32_WIFI_RRM_SUPPORT || CONFIG_ESP32_WIFI_WNM_SUPPORT */

#if defined(CONFIG_ESP32_WIFI_RRM_SUPPORT)
static int esp32_wifi_11k_cfg(const struct device *dev __unused, struct net_if *iface,
			      struct wifi_11k_params *params)
{
	if (!esp32_wifi_is_sta_iface(iface)) {
		return -ENOTSUP;
	}

	if (params->oper == WIFI_MGMT_GET) {
		params->enable_11k = esp32_data.enable_11k;
		return 0;
	}

	if (esp32_data.enable_11k != params->enable_11k) {
		esp32_data.enable_11k = params->enable_11k;
		LOG_INF("802.11k %s, takes effect on the next connection",
			params->enable_11k ? "enabled" : "disabled");
	}

	return 0;
}

static bool esp32_wifi_bss_support_neighbor_rep(const struct device *dev __unused,
						struct net_if *iface)
{
	if (!esp32_wifi_is_sta_iface(iface)) {
		return false;
	}

	return esp_rrm_is_rrm_supported_connection();
}
#endif /* CONFIG_ESP32_WIFI_RRM_SUPPORT */

#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
static int esp32_wifi_bss_ext_capab(const struct device *dev __unused, struct net_if *iface,
				    int capab)
{
	if (!esp32_wifi_is_sta_iface(iface)) {
		return 0;
	}

	if (capab != WIFI_EXT_CAPAB_BSS_TRANSITION) {
		/* Only BSS transition is answered; the rest read as absent. */
		return 0;
	}

	return esp_wnm_is_btm_supported_connection() ? 1 : 0;
}

/* Zephyr's IEEE 802.11v Table 7-43x codes and the library's own enumeration do
 * not share values, so they cannot be cast into each other.
 */
static enum btm_query_reason esp32_wifi_btm_reason(uint8_t reason)
{
	switch (reason) {
	case WIFI_BTM_QUERY_REASON_LOW_RSSI:
		return REASON_RSSI;
	case WIFI_BTM_QUERY_REASON_LEAVING_ESS:
	case WIFI_BTM_QUERY_REASON_UNSPECIFIED:
	default:
		return REASON_UNSPECIFIED;
	}
}

static int esp32_wifi_btm_query(const struct device *dev __unused, struct net_if *iface,
				uint8_t reason)
{
	int ret;

	if (!esp32_wifi_is_sta_iface(iface)) {
		return -ENOTSUP;
	}

	if (esp32_data.state == ESP32_STA_ROAMING) {
		/* Stops the roaming waterfall rather than spending a retry. */
		LOG_DBG("BSS transition in progress, skip");
		return -EALREADY;
	}

	if (esp32_data.state != ESP32_STA_CONNECTED) {
		LOG_ERR("BTM query requires an active connection");
		return -ENOTCONN;
	}

	/* Let the supplicant attach the candidates it has cached. */
	ret = esp_wnm_send_bss_transition_mgmt_query(esp32_wifi_btm_reason(reason), NULL, 1);
	if (ret < 0) {
		LOG_ERR("Failed to send BTM query (%d)", ret);
		return esp32_wifi_supplicant_err(ret);
	}

	return 0;
}
#endif /* CONFIG_ESP32_WIFI_WNM_SUPPORT */

static int esp32_wifi_dev_init(const struct device *dev)
{
#if CONFIG_SOC_SERIES_ESP32S2 || CONFIG_SOC_SERIES_ESP32C3
	adc2_cal_include();
#endif /* CONFIG_SOC_SERIES_ESP32S2 || CONFIG_SOC_SERIES_ESP32C3 */

	wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
	esp_err_t ret;

	k_mutex_init(&esp32_data.send_lock);
	k_sem_init(&esp32_data.tx_done_sem, 0, 1);
	k_work_init_delayable(&esp32_data.connect_retry_work, esp32_wifi_connect_retry_work);
	k_work_init_delayable(&esp32_data.connect_timeout_work, esp32_wifi_connect_timeout_work);
#if defined(ESP32_WIFI_LINK_HOLD)
	k_work_init_delayable(&esp32_data.link_hold_work, esp32_wifi_link_hold_work);
#endif
#if defined(CONFIG_ESP32_WIFI_RRM_SUPPORT)
	esp32_data.enable_11k = true;
#endif
#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
	k_work_init_delayable(&esp32_data.roam_timeout_work, esp32_wifi_roam_timeout_work);
#endif
#if defined(CONFIG_ESP32_WIFI_SIGNAL_CHANGE_EVENT)
	k_work_init_delayable(&esp32_data.rssi_recover_work, esp32_wifi_rssi_recover_work);
#endif
#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
	k_mutex_init(&esp32_ap_sta_data.send_lock);
	k_sem_init(&esp32_ap_sta_data.tx_done_sem, 0, 1);
#endif

	ret = esp_wifi_init(&config);

	if (ret == ESP_ERR_NO_MEM) {
		LOG_ERR("Not enough memory to initialize Wi-Fi.");
		LOG_ERR("Consider increasing CONFIG_HEAP_MEM_POOL_SIZE value.");
		return -ENOMEM;
	} else if (ret != ESP_OK) {
		LOG_ERR("Unable to initialize the Wi-Fi: %d", ret);
		return -EIO;
	}

	ret = esp_wifi_set_mode(ESP32_WIFI_MODE_NULL);
	if (ret != ESP_OK) {
		LOG_ERR("Fail to set Wi-Fi mode: %d", ret);
		return -EIO;
	}

	/* Start Wi-Fi early to enable coexistence for WiFi/BT operation. */
	ret = esp32_wifi_start();
	if (ret != ESP_OK) {
		LOG_ERR("Unable to start the Wi-Fi: %d", ret);
		return -EIO;
	}

	ret = esp_wifi_set_ps(ESP32_WIFI_STA_PS_TYPE);
	if (ret != ESP_OK) {
		LOG_WRN("Unable to set the Wi-Fi power save mode: %d", ret);
	}

	return pm_device_driver_init(dev, esp32_wifi_pm_action);
}

static int esp32_wifi_set_config(const struct device *dev __unused,
				 struct net_if *iface,
				 enum ethernet_config_type type,
				 const struct ethernet_config *config)
{
	struct esp32_wifi_runtime *dev_data = esp32_wifi_data_get(iface);

	if (type == ETHERNET_CONFIG_TYPE_MAC_ADDRESS) {
		wifi_interface_t ifx = ESP_IF_WIFI_STA;
		esp_err_t ret;
	#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
		if (iface == esp32_wifi_iface_ap) {
			ifx = ESP_IF_WIFI_AP;
		}
	#else
		ret = esp_wifi_set_mode(ESP32_WIFI_MODE_STA);

		if (ret != ESP_OK) {
			LOG_ERR("Failed to set WiFi mode: %d", ret);
			return -EIO;
		}
	#endif
		ret = esp_wifi_set_mac(ifx, config->mac_address.addr);
		if (ret != ESP_OK) {
			LOG_ERR("Failed to set MAC address: %d", ret);
			return -EIO;
		}

		memcpy(dev_data->mac_addr, config->mac_address.addr, sizeof(dev_data->mac_addr));

		return 0;
	}

	return -ENOTSUP;
}

static void esp32_wifi_fill_chan_info(struct wifi_reg_chan_info *info, uint8_t chan, int8_t power,
				      bool is_5g)
{
	if (is_5g) {
		info->center_frequency = 5000 + chan * 5;
	} else {
		info->center_frequency = (chan == ESP32_WIFI_CHAN_14) ? 2484 : (2407 + chan * 5);
	}

	info->max_power = power;
	info->supported = 1;
	info->passive_only = (!is_5g && chan == ESP32_WIFI_CHAN_14) ? 1 : 0;
	info->dfs =
		(is_5g && chan >= ESP32_WIFI_DFS_CHAN_LO && chan <= ESP32_WIFI_DFS_CHAN_HI) ? 1 : 0;
}

static unsigned int esp32_wifi_fill_5g(struct wifi_reg_domain *reg_domain, unsigned int written,
				       const wifi_country_t *country)
{
#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_WIFI_SUPPORT_5G)
	/* An all-zero mask means every channel allowed by the regulatory rules. */
	uint32_t mask =
		(country->wifi_5g_channel_mask == 0U) ? UINT32_MAX : country->wifi_5g_channel_mask;

	for (unsigned int i = 0; i < ARRAY_SIZE(esp32_wifi_5g_chan); i++) {
		if (written >= MAX_REG_CHAN_NUM) {
			break;
		}

		if ((mask & BIT(i + 1)) == 0U) {
			continue;
		}

		esp32_wifi_fill_chan_info(&reg_domain->chan_info[written], esp32_wifi_5g_chan[i],
					  country->max_tx_power, true);
		written++;
	}
#else
	ARG_UNUSED(reg_domain);
	ARG_UNUSED(country);
#endif

	return written;
}

static unsigned int esp32_wifi_count_5g(const wifi_country_t *country)
{
#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_WIFI_SUPPORT_5G)
	uint32_t mask =
		(country->wifi_5g_channel_mask == 0U) ? UINT32_MAX : country->wifi_5g_channel_mask;
	unsigned int count = 0;

	for (unsigned int i = 0; i < ARRAY_SIZE(esp32_wifi_5g_chan); i++) {
		if ((mask & BIT(i + 1)) != 0U) {
			count++;
		}
	}

	return count;
#else
	ARG_UNUSED(country);
	return 0;
#endif
}

static int esp32_wifi_reg_domain(const struct device *dev __unused, struct net_if *iface __unused,
				 struct wifi_reg_domain *reg_domain)
{
	wifi_country_t country;
	char cc[WIFI_COUNTRY_CODE_LEN + 2];
	unsigned int written = 0;
	esp_err_t ret;

	if (reg_domain == NULL) {
		return -EINVAL;
	}

	if (reg_domain->oper == WIFI_MGMT_SET) {
		memcpy(cc, reg_domain->country_code, WIFI_COUNTRY_CODE_LEN);

		/* Zephyr spells the worldwide domain "00", the Espressif
		 * regulatory table calls it "01".
		 */
		if (cc[0] == '0' && cc[1] == '0') {
			cc[1] = '1';
		}

		/* The third octet selects the operating environment and must be
		 * ' ', 'O', 'I' or 'X'. Use ' ' to accept any environment.
		 */
		cc[WIFI_COUNTRY_CODE_LEN] = ' ';
		cc[WIFI_COUNTRY_CODE_LEN + 1] = '\0';

		/* Forcing the domain means ignoring what the surrounding APs
		 * advertise, so it maps to disabling 802.11d.
		 */
		ret = esp_wifi_set_country_code(cc, !reg_domain->force);
		if (ret != ESP_OK) {
			LOG_ERR("Failed to set country code (%d)", ret);
			return -EIO;
		}

		return 0;
	}

	if (reg_domain->oper != WIFI_MGMT_GET) {
		return -EINVAL;
	}

	ret = esp_wifi_get_country(&country);
	if (ret != ESP_OK) {
		LOG_ERR("Failed to get country (%d)", ret);
		return -EIO;
	}

	memcpy(reg_domain->country_code, country.cc, WIFI_COUNTRY_CODE_LEN);

	if (reg_domain->country_code[0] == '0' && reg_domain->country_code[1] == '1') {
		reg_domain->country_code[1] = '0';
	}

	if (reg_domain->chan_info == NULL) {
		reg_domain->num_channels =
			MIN(country.nchan + esp32_wifi_count_5g(&country), MAX_REG_CHAN_NUM);
		return 0;
	}

	/* num_channels is an output: callers pass a MAX_REG_CHAN_NUM buffer
	 * without setting it, so clamp to the buffer, not to its value.
	 */
	for (unsigned int i = 0; i < country.nchan && written < MAX_REG_CHAN_NUM; i++) {
		esp32_wifi_fill_chan_info(&reg_domain->chan_info[written], country.schan + i,
					  country.max_tx_power, false);
		written++;
	}

	written = esp32_wifi_fill_5g(reg_domain, written, &country);

	reg_domain->num_channels = written;

	return 0;
}

static const struct wifi_mgmt_ops esp32_wifi_mgmt = {
	.scan = esp32_wifi_scan,
	.connect = esp32_wifi_connect,
	.disconnect = esp32_wifi_disconnect,
	.ap_enable = esp32_wifi_ap_enable,
	.ap_disable = esp32_wifi_ap_disable,
	.iface_status = esp32_wifi_status,
	.set_power_save = esp32_wifi_set_power_save,
	.reg_domain = esp32_wifi_reg_domain,
#if defined(CONFIG_ESP32_WIFI_RRM_SUPPORT)
	.cfg_11k = esp32_wifi_11k_cfg,
	/*
	 * send_11k_neighbor_request is deliberately not registered: the library
	 * hands the report on without keeping the access points it names, and
	 * the raw elements are not in the text form the Wi-Fi management layer
	 * takes, so the request would return success and deliver nothing. It is
	 * registered once the report can reach the application.
	 */
	.bss_support_neighbor_rep = esp32_wifi_bss_support_neighbor_rep,
#endif
#if defined(CONFIG_ESP32_WIFI_WNM_SUPPORT)
	.bss_ext_capab = esp32_wifi_bss_ext_capab,
	.btm_query = esp32_wifi_btm_query,
#endif
#if defined(CONFIG_ESP32_WIFI_ENTERPRISE)
	.enterprise_creds = esp32_wifi_enterprise_creds,
#endif
#if defined(CONFIG_NET_STATISTICS_WIFI)
	.get_stats = esp32_wifi_get_stats,
	.reset_stats = esp32_wifi_reset_stats,
#endif
};

static DEVICE_API(wifi_native, esp32_api) = {
	.wifi_iface.iface_api.init = esp32_wifi_init,
	.wifi_iface.set_config = esp32_wifi_set_config,
	.wifi_iface.send = esp32_wifi_send,
	.wifi_mgmt_api = &esp32_wifi_mgmt,
};

PM_DEVICE_DT_INST_DEFINE(0, esp32_wifi_pm_action);

NET_DEVICE_DT_INST_DEFINE(0, esp32_wifi_dev_init, PM_DEVICE_DT_INST_GET(0), &esp32_data, NULL,
			  CONFIG_WIFI_INIT_PRIORITY, &esp32_api, ETHERNET_L2,
			  NET_L2_GET_CTX_TYPE(ETHERNET_L2), NET_ETH_MTU);

#if defined(CONFIG_ESP32_WIFI_AP_STA_MODE)
NET_DEVICE_DT_INST_ADD_IFACE(0, ETHERNET_L2, NET_L2_GET_CTX_TYPE(ETHERNET_L2), NET_ETH_MTU, 1);

DEFINE_WIFI_NM_INSTANCE(esp32_wifi_nm, &esp32_wifi_mgmt);
#endif

#if defined(CONFIG_NET_CONNECTION_MANAGER_CONNECTIVITY_WIFI_MGMT)
CONNECTIVITY_WIFI_MGMT_BIND(Z_DEVICE_DT_DEV_ID(DT_DRV_INST(0)));
#endif

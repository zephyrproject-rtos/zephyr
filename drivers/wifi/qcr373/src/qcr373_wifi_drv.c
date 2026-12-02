#define DT_DRV_COMPAT qcom_qcr373_wifi

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_l2.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/dhcpv4.h>
#include <zephyr/net/dhcpv4_server.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE)
#include <zephyr/net/conn_mgr/connectivity_wifi_mgmt.h>
#include <zephyr/net/wifi_nm.h>
#endif

#include "qcr373_wifi_drv_priv.h"

#include "fhost_wpa.h"
#include "net_al.h"
#include "platform_al.h"
#include "qcr373_wifi.h"
#include "rtos_al.h"
#include "wifi_mgmr.h"
#include <wifi_mgmr_ext.h>

LOG_MODULE_REGISTER(qcr373_wifi, CONFIG_WIFI_LOG_LEVEL);

#define TX_BUF_ALLOC_TIMEOUT (-1)
#define DHCPV4_MASK (NET_EVENT_IPV4_DHCP_BOUND | NET_EVENT_IPV4_DHCP_STOP)
#define WEP_PASSWORD_BUF_LEN (13 * 2 + 1)
#define QCR373_MONITOR_DEFAULT_CHANNEL 6U
#define QCR373_MONITOR_DEFAULT_FILTER WIFI_PACKET_FILTER_MGMT
#define QCR373_MONITOR_LOG_LIMIT 32U
#define QCR373_MONITOR_WIFI_MGMT_TYPE 0U
#define QCR373_MONITOR_WIFI_CTRL_TYPE 1U
#define QCR373_MONITOR_WIFI_DATA_TYPE 2U
#define QCR373_WIFI_PS_TIMEOUT_MIN_MS 10U
#define QCR373_WIFI_PS_TIMEOUT_MAX_MS 80U
#define QCR373_WIFI_PS_LISTEN_INTERVAL_MAX 20U
#define QCR373_TWT_WAKE_DURATION_256_US 256U
#define QCR373_TWT_WAKE_DURATION_TU_US 1024U

struct net_if *qcr373_wifi_iface;
struct qcr373_wifi_runtime qcr373_data;

#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE)
struct net_if *qcr373_wifi_iface_ap;
struct qcr373_wifi_runtime qcr373_ap_sta_data;

static struct wifi_ap_sta_info qcr373_ap_sta_cache[MACSW_REMOTE_STA_MAX];
static bool qcr373_ap_sta_cache_valid[MACSW_REMOTE_STA_MAX];
#endif

static struct net_mgmt_event_callback qcr373_dhcp_cb;

extern int fhost_tx_start(net_al_if_t net_if, net_al_tx_t net_buf,
			  cb_fhost_tx cfm_cb, void *cfm_cb_arg);

#if defined(CONFIG_SOC_WIFI_DEBUG_PRINT)
extern void mm_sec_keydump(void);
#endif

static struct net_if *qcr373_wifi_runtime_to_iface(struct qcr373_wifi_runtime *data)
{
	if (data == &qcr373_data) {
		return qcr373_wifi_iface;
	}

#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE)
	if (data == &qcr373_ap_sta_data) {
		return qcr373_wifi_iface_ap;
	}
#endif

	return NULL;
}

static void qcr373_wifi_ps_defaults_init(struct qcr373_wifi_runtime *data)
{
	data->ps.enabled = WIFI_PS_DISABLED;
	data->ps.listen_interval = 0U;
	data->ps.wakeup_mode = WIFI_PS_WAKEUP_MODE_DTIM;
	data->ps.mode = WIFI_PS_MODE_LEGACY;
	data->ps.timeout_ms = 0U;
	data->ps.exit_strategy = WIFI_PS_EXIT_CUSTOM_ALGO;
}

static bool qcr373_wifi_is_sta_runtime(const struct qcr373_wifi_runtime *data)
{
	return data == &qcr373_data;
}

static bool qcr373_wifi_is_sta_connected(const struct qcr373_wifi_runtime *data)
{
	return qcr373_wifi_is_sta_runtime(data) && data->state == QCR373_STA_CONNECTED;
}

static int qcr373_wifi_ps_fail(struct wifi_ps_params *params,
			      enum wifi_config_ps_param_fail_reason reason, int err)
{
	params->fail_reason = reason;
	return err;
}

static int qcr373_wifi_twt_fail(struct wifi_twt_params *params,
			       enum wifi_twt_fail_reason reason, int err)
{
	params->fail_reason = reason;
	return err;
}

static uint64_t qcr373_wifi_twt_interval_us(const struct twt_status_info *flow)
{
	uint64_t interval;

	if (flow->wake_int_exp >= 63U) {
		return WIFI_MAX_TWT_INTERVAL_US;
	}

	interval = (uint64_t)flow->wake_int_mantissa << flow->wake_int_exp;
	return MIN(interval, (uint64_t)WIFI_MAX_TWT_INTERVAL_US);
}

static uint32_t qcr373_wifi_twt_wake_interval_us(const struct twt_status_info *flow)
{
	uint32_t unit_us = flow->wake_dur_unit ? QCR373_TWT_WAKE_DURATION_TU_US :
						 QCR373_TWT_WAKE_DURATION_256_US;

	return (uint32_t)flow->min_twt_wake_dur * unit_us;
}

static void qcr373_wifi_twt_flow_to_zephyr(const struct twt_status_info *src,
					  struct wifi_twt_flow_info *dst)
{
	*dst = (struct wifi_twt_flow_info){
		.twt_interval = qcr373_wifi_twt_interval_us(src),
		.dialog_token = 0U,
		.flow_id = src->flow_id,
		.negotiation_type = WIFI_TWT_INDIVIDUAL,
		.responder = false,
		.trigger = (src->flow_type & BIT(4)) != 0U,
		.implicit = (src->flow_type & BIT(5)) != 0U,
		.announce = (src->flow_type & BIT(0)) == 0U,
		.twt_wake_interval = qcr373_wifi_twt_wake_interval_us(src),
		.twt_wake_ahead_duration = 0U,
	};
}

static int qcr373_wifi_twt_encode_wake_duration(struct wifi_twt_params *params,
					       twt_setup_params_struct_t *setup)
{
	uint32_t wake_us = params->setup.twt_wake_interval;
	uint32_t dur;

	if (wake_us == 0U) {
		return qcr373_wifi_twt_fail(params, WIFI_TWT_FAIL_UNSPECIFIED,
					   -EINVAL);
	}

	dur = DIV_ROUND_UP(wake_us, QCR373_TWT_WAKE_DURATION_256_US);
	if (dur <= UINT8_MAX) {
		setup->wake_dur_unit = false;
		setup->min_twt_wake_dur = (uint8_t)dur;
		return 0;
	}

	dur = DIV_ROUND_UP(wake_us, QCR373_TWT_WAKE_DURATION_TU_US);
	if (dur <= UINT8_MAX) {
		setup->wake_dur_unit = true;
		setup->min_twt_wake_dur = (uint8_t)dur;
		return 0;
	}

	return qcr373_wifi_twt_fail(params, WIFI_TWT_FAIL_UNSPECIFIED,
				   -EINVAL);
}

static int qcr373_wifi_twt_setup(struct wifi_twt_params *params)
{
	twt_setup_params_struct_t setup = { 0 };
	int ret;

	if (params->negotiation_type != WIFI_TWT_INDIVIDUAL) {
		return qcr373_wifi_twt_fail(params,
					   WIFI_TWT_FAIL_OPERATION_NOT_SUPPORTED,
					   -ENOTSUP);
	}

	if ((params->setup_cmd != WIFI_TWT_SETUP_CMD_REQUEST) &&
	    (params->setup_cmd != WIFI_TWT_SETUP_CMD_SUGGEST) &&
	    (params->setup_cmd != WIFI_TWT_SETUP_CMD_DEMAND)) {
		return qcr373_wifi_twt_fail(params,
					   WIFI_TWT_FAIL_OPERATION_NOT_SUPPORTED,
					   -ENOTSUP);
	}

	if (params->setup.announce || !params->setup.implicit ||
	    params->setup.responder || params->setup.trigger) {
		return qcr373_wifi_twt_fail(params,
					   WIFI_TWT_FAIL_OPERATION_NOT_SUPPORTED,
					   -ENOTSUP);
	}

	ret = qcr373_wifi_twt_encode_wake_duration(params, &setup);
	if (ret != 0) {
		return ret;
	}

	setup.setup_type = (uint8_t)params->setup_cmd;
	setup.flow_type = 1U;
	setup.wake_int_exp = params->setup.twt_exponent;
	setup.wake_int_mantissa = params->setup.twt_mantissa;

	if (wifi_mgmr_sta_twt_setup(&setup) != 0) {
		return qcr373_wifi_twt_fail(params, WIFI_TWT_FAIL_CMD_EXEC_FAIL,
					   -EIO);
	}

	return 0;
}

static int qcr373_wifi_twt_teardown(struct wifi_twt_params *params)
{
	twt_teardown_params_struct_t teardown = { 0 };

	if (params->negotiation_type != WIFI_TWT_INDIVIDUAL) {
		return qcr373_wifi_twt_fail(params,
					   WIFI_TWT_FAIL_OPERATION_NOT_SUPPORTED,
					   -ENOTSUP);
	}

	if (!params->teardown.teardown_all &&
	    (params->flow_id >= WIFI_MAX_TWT_FLOWS)) {
		return qcr373_wifi_twt_fail(params, WIFI_TWT_FAIL_INVALID_FLOW_ID,
					   -EINVAL);
	}

	teardown.neg_type = (uint8_t)params->negotiation_type;
	teardown.all_twt = params->teardown.teardown_all ? 1U : 0U;
	teardown.id = params->flow_id;

	if (wifi_mgmr_sta_twt_teardown(&teardown) != 0) {
		params->teardown_status = WIFI_TWT_TEARDOWN_FAILED;
		return qcr373_wifi_twt_fail(params, WIFI_TWT_FAIL_CMD_EXEC_FAIL,
					   -EIO);
	}

	params->teardown_status = WIFI_TWT_TEARDOWN_SUCCESS;
	return 0;
}

static int qcr373_wifi_apply_sta_ps(struct qcr373_wifi_runtime *data,
				   enum wifi_ps enabled)
{
	int ret;

	if (enabled == WIFI_PS_ENABLED) {
		ret = wifi_mgmr_sta_ps_enter();
	} else if (enabled == WIFI_PS_DISABLED) {
		ret = wifi_mgmr_sta_ps_exit();
	} else {
		return -EINVAL;
	}

	if (ret != 0) {
		return -EIO;
	}

	data->ps.enabled = enabled;
	return 0;
}

static struct qcr373_wifi_runtime *qcr373_wifi_scan_runtime_get(void)
{
	if (qcr373_data.scan_cb != NULL) {
		return &qcr373_data;
	}

#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE)
	if (qcr373_ap_sta_data.scan_cb != NULL) {
		return &qcr373_ap_sta_data;
	}
#endif

	return NULL;
}

static const char *qcr373_wifi_monitor_itf_get(const struct qcr373_wifi_runtime *data)
{
	if (data == &qcr373_data) {
		return "wl0";
	}

	return NULL;
}

static uint16_t qcr373_wifi_channel_to_freq(uint16_t channel, enum wifi_frequency_bands band)
{
	if (band == WIFI_FREQ_BAND_UNKNOWN) {
		band = channel > 14U ? WIFI_FREQ_BAND_5_GHZ : WIFI_FREQ_BAND_2_4_GHZ;
	}

	switch (band) {
	case WIFI_FREQ_BAND_2_4_GHZ:
		return phy_channel_to_freq(PHY_BAND_2G4, channel);
	case WIFI_FREQ_BAND_5_GHZ:
		return phy_channel_to_freq(PHY_BAND_5G, channel);
	default:
		return 0U;
	}
}

static bool qcr373_wifi_state_connected(uint8_t state)
{
	return state == QCR373_STA_CONNECTING || state == QCR373_STA_CONNECTED ||
	       state == QCR373_AP_STARTED || state == QCR373_AP_CONNECTED;
}

static bool qcr373_wifi_state_active(uint8_t state)
{
	return qcr373_wifi_state_connected(state) || state == QCR373_AP_DISCONNECTED;
}

static bool qcr373_wifi_monitor_frame_allowed(struct qcr373_wifi_runtime *data,
					     struct fhost_frame_info *info)
{
	uint8_t filter = data->monitor_filter;
	uint8_t frame_type;

	if (info->payload == NULL || info->length < sizeof(uint16_t)) {
		return true;
	}

	if (filter == 0U || (filter & WIFI_PACKET_FILTER_ALL) != 0U) {
		return true;
	}

	frame_type = (sys_get_le16(info->payload) >> 2) & 0x3U;
	switch (frame_type) {
	case QCR373_MONITOR_WIFI_MGMT_TYPE:
		return (filter & WIFI_PACKET_FILTER_MGMT) != 0U;
	case QCR373_MONITOR_WIFI_CTRL_TYPE:
		return (filter & WIFI_PACKET_FILTER_CTRL) != 0U;
	case QCR373_MONITOR_WIFI_DATA_TYPE:
		return (filter & WIFI_PACKET_FILTER_DATA) != 0U;
	default:
		return false;
	}
}

static const char *qcr373_wifi_monitor_frame_type(struct fhost_frame_info *info)
{
	uint8_t frame_type;
	uint8_t frame_subtype;

	if (info->payload == NULL || info->length < sizeof(uint16_t)) {
		return "unsupported";
	}

	frame_type = (sys_get_le16(info->payload) >> 2) & 0x3U;
	frame_subtype = (sys_get_le16(info->payload) >> 4) & 0xfU;

	switch (frame_type) {
	case QCR373_MONITOR_WIFI_MGMT_TYPE:
		switch (frame_subtype) {
		case 4:
			return "probe_req";
		case 5:
			return "probe_resp";
		case 8:
			return "beacon";
		default:
			return "mgmt";
		}
	case QCR373_MONITOR_WIFI_CTRL_TYPE:
		return "ctrl";
	case QCR373_MONITOR_WIFI_DATA_TYPE:
		return "data";
	default:
		return "reserved";
	}
}

static void qcr373_wifi_monitor_cb(struct fhost_frame_info *info, void *arg)
{
	struct qcr373_wifi_runtime *data = arg;

	if (data == NULL || info == NULL) {
		return;
	}

	if (!qcr373_wifi_monitor_frame_allowed(data, info)) {
		data->monitor_rx_dropped++;
		return;
	}

	data->monitor_rx_count++;
#if defined(CONFIG_NET_STATISTICS_WIFI)
	data->stats.pkts.rx++;
	data->stats.bytes.received += info->length;
#endif

	if (data->monitor_rx_count <= QCR373_MONITOR_LOG_LIMIT) {
		LOG_INF("Sniffer frame type=%s freq=%u rssi=%d len=%u",
			qcr373_wifi_monitor_frame_type(info), info->freq, info->rssi, info->length);
	} else if (data->monitor_rx_count == QCR373_MONITOR_LOG_LIMIT + 1U) {
		LOG_INF("Sniffer frame log limit reached; use wifi packet_filter to adjust capture");
	}
}

static int qcr373_wifi_monitor_disable(struct qcr373_wifi_runtime *data)
{
	wifi_mgmr_sniffer_item_t sniffer_item = { 0 };
	const char *itf = qcr373_wifi_monitor_itf_get(data);

	if (!data->monitor_enabled) {
		return 0;
	}

	if (itf == NULL) {
		return -ENOTSUP;
	}

	sniffer_item.itf = (char *)itf;
	if (wifi_mgmr_sniffer_disable(sniffer_item) != 0) {
		return -EIO;
	}

	data->monitor_enabled = false;
	data->state = QCR373_STA_STARTED;
	return 0;
}

static int qcr373_wifi_monitor_enable(struct qcr373_wifi_runtime *data)
{
	wifi_mgmr_sniffer_item_t sniffer_item = { 0 };
	const char *itf = qcr373_wifi_monitor_itf_get(data);
	uint16_t channel = data->monitor_channel;
	enum wifi_frequency_bands band = data->monitor_band;
	uint16_t freq;

	if (itf == NULL) {
		return -ENOTSUP;
	}

	if (channel == 0U) {
		channel = QCR373_MONITOR_DEFAULT_CHANNEL;
		band = WIFI_FREQ_BAND_2_4_GHZ;
	}

	freq = qcr373_wifi_channel_to_freq(channel, band);
	if (freq == 0U) {
		return -EINVAL;
	}

	if (data->monitor_enabled) {
		int ret = qcr373_wifi_monitor_disable(data);

		if (ret != 0) {
			return ret;
		}
	}

	sniffer_item.itf = (char *)itf;
	sniffer_item.type = 20U;
	sniffer_item.prim20_freq = freq;
	sniffer_item.cb = qcr373_wifi_monitor_cb;
	sniffer_item.cb_arg = data;

	if (wifi_mgmr_sniffer_enable(sniffer_item) != 0) {
		return -EIO;
	}

	data->monitor_channel = channel;
	data->monitor_band = band;
	data->monitor_enabled = true;
	data->monitor_rx_count = 0U;
	data->monitor_rx_dropped = 0U;
	data->state = QCR373_STA_MONITOR;

	LOG_INF("Sniffer enabled on %s channel=%u freq=%u filter=0x%x", itf, channel, freq,
		data->monitor_filter);
	return 0;
}

static enum wifi_security_type qcr373_wifi_security_to_zephyr(uint8_t soc_security)
{
	switch (soc_security) {
	case WIFI_EVENT_BEACON_IND_AUTH_WPA3_SAE:
		return WIFI_SECURITY_TYPE_SAE;
	case WIFI_EVENT_BEACON_IND_AUTH_WPA2_PSK_WPA3_SAE:
		return WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL;
	case WIFI_EVENT_BEACON_IND_AUTH_OPEN:
		return WIFI_SECURITY_TYPE_NONE;
	case WIFI_EVENT_BEACON_IND_AUTH_WEP:
		return WIFI_SECURITY_TYPE_WEP;
	case WIFI_EVENT_BEACON_IND_AUTH_WPA_PSK:
		return WIFI_SECURITY_TYPE_WPA_PSK;
	case WIFI_EVENT_BEACON_IND_AUTH_WPA2_PSK:
		return WIFI_SECURITY_TYPE_PSK;
	case WIFI_EVENT_BEACON_IND_AUTH_WPA_WPA2_PSK:
		return WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL;
	default:
		return WIFI_SECURITY_TYPE_UNKNOWN;
	}
}

static enum wifi_link_mode qcr373_wifi_link_mode_from_phy(int phy_mode)
{
	if (phy_mode == WIFI_MODE_802_11B) {
		return WIFI_1;
	}

	if (phy_mode == (WIFI_MODE_802_11B | WIFI_MODE_802_11G)) {
		return WIFI_3;
	}

	if (phy_mode == (WIFI_MODE_802_11B | WIFI_MODE_802_11G | WIFI_MODE_802_11N_2_4)) {
		return WIFI_4;
	}

	if (phy_mode ==
	    (WIFI_MODE_802_11B | WIFI_MODE_802_11G | WIFI_MODE_802_11N_2_4 |
	     WIFI_MODE_802_11AX_2_4)) {
		return WIFI_6;
	}

	return WIFI_LINK_MODE_UNKNOWN;
}

static int qcr373_wifi_copy_bytes(char *dst, size_t dst_size, const uint8_t *src, size_t src_len)
{
	if (src == NULL && src_len != 0U) {
		return -EINVAL;
	}

	if (src_len >= dst_size) {
		return -EINVAL;
	}

	if (src_len != 0U) {
		memcpy(dst, src, src_len);
	}

	dst[src_len] = '\0';
	return 0;
}

static void qcr373_wifi_format_bssid(const uint8_t *bssid, char *buf, size_t buf_size)
{
	if (bssid == NULL || buf == NULL || buf_size < MGMR_BSSID_LEN) {
		return;
	}

	snprintk(buf, buf_size, "%02X:%02X:%02X:%02X:%02X:%02X", bssid[0], bssid[1], bssid[2],
		 bssid[3], bssid[4], bssid[5]);
}

static uint8_t qcr373_wifi_mfp_to_pmf_cfg(enum wifi_mfp_options mfp, bool encrypted)
{
	switch (mfp) {
	case WIFI_MFP_DISABLE:
		return 0U;
	case WIFI_MFP_OPTIONAL:
		return 1U;
	case WIFI_MFP_REQUIRED:
		return 2U;
	default:
		return encrypted ? 1U : 0U;
	}
}

static enum wifi_mfp_options qcr373_wifi_pmf_cfg_to_mfp(uint8_t pmf_cfg)
{
	switch (pmf_cfg) {
	case 0U:
		return WIFI_MFP_DISABLE;
	case 1U:
		return WIFI_MFP_OPTIONAL;
	case 2U:
		return WIFI_MFP_REQUIRED;
	default:
		return WIFI_MFP_UNKNOWN;
	}
}

static const char *qcr373_wifi_security_to_akm(enum wifi_security_type security)
{
	switch (security) {
	case WIFI_SECURITY_TYPE_WEP:
	case WIFI_SECURITY_TYPE_WEP_OPEN:
	case WIFI_SECURITY_TYPE_WEP_SHARED:
		return "WEP";
	case WIFI_SECURITY_TYPE_WPA_PSK:
		return "WPA";
	case WIFI_SECURITY_TYPE_PSK:
	case WIFI_SECURITY_TYPE_PSK_SHA256:
		return "WPA2";
	case WIFI_SECURITY_TYPE_SAE:
	case WIFI_SECURITY_TYPE_SAE_H2E:
	case WIFI_SECURITY_TYPE_SAE_AUTO:
		return "WPA3";
	case WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL:
		return "WPA2,WPA3";
	default:
		return NULL;
	}
}

static void qcr373_wifi_bin_to_hex(const uint8_t *in, size_t in_len, char *out)
{
	static const char hex[] = "0123456789ABCDEF";

	for (size_t i = 0; i < in_len; i++) {
		out[i * 2U] = hex[in[i] >> 4];
		out[i * 2U + 1U] = hex[in[i] & 0x0fU];
	}

	out[in_len * 2U] = '\0';
}

static bool qcr373_wifi_is_hex_string(const char *str)
{
	size_t len = strlen(str);

	if ((len % 2U) != 0U) {
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		char c = str[i];

		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
		      (c >= 'A' && c <= 'F'))) {
			return false;
		}
	}

	return true;
}

static int qcr373_wifi_convert_wep_password(const char *in, char *out)
{
	size_t len = strlen(in);

	memset(out, 0, WEP_PASSWORD_BUF_LEN);

	if (len == 5U || len == 13U) {
		qcr373_wifi_bin_to_hex((const uint8_t *)in, len, out);
		return 0;
	}

	if (len == 10U || len == 26U) {
		if (!qcr373_wifi_is_hex_string(in)) {
			return -EINVAL;
		}

		memcpy(out, in, len);
		out[len] = '\0';
		return 0;
	}

	return -EINVAL;
}

static void qcr373_net_mgmt_event_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
					 struct net_if *iface)
{
	ARG_UNUSED(cb);

	switch (mgmt_event) {
	case NET_EVENT_IPV4_DHCP_BOUND:
		platform_post_event(EV_WIFI, CODE_WIFI_ON_GOT_IP, 0);
		wifi_mgmt_raise_connect_result_event(iface, 0);
		break;
	default:
		break;
	}
}

#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE) && defined(CONFIG_NET_DHCPV4_SERVER)
static int qcr373_wifi_ap_ipv4_config(struct net_if *iface)
{
	struct net_in_addr ap_addr;
	struct net_in_addr netmask;
	struct net_in_addr dhcp_base;
	int ret;

	if (net_addr_pton(NET_AF_INET, CONFIG_QCR373_WIFI_SOFTAP_IP_ADDRESS, &ap_addr) < 0) {
		LOG_ERR("Invalid CONFIG_QCR373_WIFI_SOFTAP_IP_ADDRESS");
		return -EINVAL;
	}

	if (net_addr_pton(NET_AF_INET, CONFIG_QCR373_WIFI_SOFTAP_IP_MASK, &netmask) < 0) {
		LOG_ERR("Invalid CONFIG_QCR373_WIFI_SOFTAP_IP_MASK");
		return -EINVAL;
	}

	if (net_addr_pton(NET_AF_INET, CONFIG_QCR373_WIFI_SOFTAP_IP_BASE, &dhcp_base) < 0) {
		LOG_ERR("Invalid CONFIG_QCR373_WIFI_SOFTAP_IP_BASE");
		return -EINVAL;
	}

	if (net_if_ipv4_addr_add(iface, &ap_addr, NET_ADDR_MANUAL, 0) == NULL) {
		LOG_ERR("Failed to add SoftAP IPv4 address");
		return -EIO;
	}

	net_if_ipv4_set_gw(iface, &ap_addr);
	if (!net_if_ipv4_set_netmask_by_addr(iface, &ap_addr, &netmask)) {
		LOG_ERR("Failed to set SoftAP IPv4 netmask");
		net_if_ipv4_addr_rm(iface, &ap_addr);
		return -EIO;
	}

	ret = net_dhcpv4_server_start(iface, &dhcp_base);
	if (ret < 0 && ret != -EALREADY) {
		LOG_ERR("Failed to start SoftAP DHCPv4 server: %d", ret);
		net_if_ipv4_addr_rm(iface, &ap_addr);
		return -EIO;
	}

	return 0;
}

static void qcr373_wifi_ap_ipv4_unconfig(struct net_if *iface)
{
	struct net_in_addr ap_addr;

	(void)net_dhcpv4_server_stop(iface);

	if (net_addr_pton(NET_AF_INET, CONFIG_QCR373_WIFI_SOFTAP_IP_ADDRESS, &ap_addr) == 0) {
		net_if_ipv4_addr_rm(iface, &ap_addr);
	}
}
#endif /* CONFIG_QCR373_WIFI_AP_STA_MODE && CONFIG_NET_DHCPV4_SERVER */

static int qcr373_wifi_send(const struct device *dev, struct net_pkt *pkt)
{
	struct qcr373_wifi_runtime *data = dev->data;
	struct net_if *iface = qcr373_wifi_runtime_to_iface(data);
#if defined(CONFIG_NET_STATISTICS_WIFI)
	struct net_eth_hdr *hdr = NET_ETH_HDR(pkt);
#endif
	int res;
	int pkt_len;
	void *net_buf = NULL;

	if (iface == NULL) {
		return -EIO;
	}

	if (data == &qcr373_data && data->state != QCR373_STA_CONNECTED) {
		return -EIO;
	}

#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE)
	if (data == &qcr373_ap_sta_data && data->state != QCR373_AP_STARTED &&
	    data->state != QCR373_AP_CONNECTED) {
		return -EIO;
	}
#endif

	net_buf = net_al_tx_buf_alloc(TX_BUF_ALLOC_TIMEOUT);
	if (net_buf == NULL) {
		k_sleep(K_MSEC(1));
		return -ENOMEM;
	}

	pkt_len = net_pkt_get_len(pkt);
	net_al_tx_buf_set_len(net_buf, pkt_len);

	if (net_pkt_read(pkt, net_buf, pkt_len) < 0) {
		res = -EIO;
		goto out;
	}

	res = fhost_tx_start((net_al_if_t)iface, net_buf, NULL, NULL);
	if (res < 0) {
		goto out;
	}
	net_buf = NULL;

#if defined(CONFIG_NET_STATISTICS_WIFI)
	data->stats.bytes.sent += pkt_len;
	data->stats.pkts.tx++;

	if (net_eth_is_addr_broadcast(&hdr->dst)) {
		data->stats.broadcast.tx++;
	} else if (net_eth_is_addr_multicast(&hdr->dst)) {
		data->stats.multicast.tx++;
	} else {
		data->stats.unicast.tx++;
	}
#endif

	return 0;

out:
	if (net_buf != NULL) {
		net_al_tx_buf_free(net_buf);
	}

#if defined(CONFIG_NET_STATISTICS_WIFI)
	data->stats.errors.tx++;
#endif
	return res;
}

static void qcr373_wifi_disconnect_task(void *arg)
{
	struct qcr373_wifi_runtime *data = arg;

	if (wifi_sta_disconnect() != 0 && data->state == QCR373_STA_DISCONNECTING) {
		data->state = QCR373_STA_CONNECTED;
		wifi_mgmt_raise_disconnect_result_event(qcr373_wifi_iface, -EIO);
	}
}

static int qcr373_wifi_disconnect(const struct device *dev, struct net_if *iface)
{
	struct qcr373_wifi_runtime *data = dev->data;
	int ret;

	if (!wifi_mgmr_is_ready()) {
		return -EAGAIN;
	}

	if (data != &qcr373_data) {
		return -ENOTSUP;
	}

	if (data->state == QCR373_STA_DISCONNECTING) {
		return -EALREADY;
	}

	if (data->state != QCR373_STA_CONNECTED) {
		return -ENOTCONN;
	}

	/* FHOST waits for the WPA event using its task notification. */
	data->state = QCR373_STA_DISCONNECTING;
	ret = rtos_task_create(qcr373_wifi_disconnect_task, "DISCONNECT", APPLICATION_TASK,
			       512, data, fhost_connect_priority, NULL);
	if (ret != 0) {
		data->state = QCR373_STA_CONNECTED;
	}

	return ret;
}

static int qcr373_wifi_connect(const struct device *dev, struct net_if *iface,
				struct wifi_connect_req_params *params)
{
	struct qcr373_wifi_runtime *data = dev->data;
	wifi_mgmr_sta_connect_params_t wifi_config;
	const char *akm;
	char bssid_str[MGMR_BSSID_LEN] = { 0 };
	char wep_key[WEP_PASSWORD_BUF_LEN] = { 0 };
	bool encrypted = true;
	uint8_t pmf_cfg;
	int ret;

	if (!wifi_mgmr_is_ready()) {
		return -EAGAIN;
	}

	if (data != &qcr373_data) {
		return -ENOTSUP;
	}

	if (data->monitor_enabled) {
		return -EBUSY;
	}

	if (data->state == QCR373_STA_DISCONNECTING) {
		return -EBUSY;
	}

	if (data->state == QCR373_STA_CONNECTING || data->state == QCR373_STA_CONNECTED) {
		if (iface != NULL) {
			wifi_mgmt_raise_connect_result_event(iface, -1);
		}

		return -EALREADY;
	}

	memset(&wifi_config, 0, sizeof(wifi_config));

	ret = qcr373_wifi_copy_bytes(data->status.ssid, sizeof(data->status.ssid), params->ssid,
				    params->ssid_length);
	if (ret < 0) {
		return ret;
	}

	ret = qcr373_wifi_copy_bytes(wifi_config.ssid, sizeof(wifi_config.ssid), params->ssid,
				    params->ssid_length);
	if (ret < 0) {
		return ret;
	}

	wifi_config.ssid_len = params->ssid_length;

	akm = qcr373_wifi_security_to_akm(params->security);
	switch (params->security) {
	case WIFI_SECURITY_TYPE_NONE:
		encrypted = false;
		data->status.security = WIFI_SECURITY_TYPE_NONE;
		break;
	case WIFI_SECURITY_TYPE_WEP:
	case WIFI_SECURITY_TYPE_WEP_OPEN:
	case WIFI_SECURITY_TYPE_WEP_SHARED:
		if (qcr373_wifi_copy_bytes(data->status.key, sizeof(data->status.key), params->psk,
					  params->psk_length) < 0) {
			return -EINVAL;
		}

		if (qcr373_wifi_convert_wep_password(data->status.key, wep_key) < 0) {
			return -EINVAL;
		}

		if (qcr373_wifi_copy_bytes(wifi_config.key, sizeof(wifi_config.key),
					  (const uint8_t *)wep_key, strlen(wep_key)) < 0) {
			return -EINVAL;
		}

		wifi_config.key_len = strlen(wifi_config.key);
		data->status.security = WIFI_SECURITY_TYPE_WEP;
		break;
	case WIFI_SECURITY_TYPE_WPA_PSK:
	case WIFI_SECURITY_TYPE_PSK:
	case WIFI_SECURITY_TYPE_PSK_SHA256:
	case WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL:
		if (qcr373_wifi_copy_bytes(data->status.key, sizeof(data->status.key), params->psk,
					  params->psk_length) < 0) {
			return -EINVAL;
		}

		if (qcr373_wifi_copy_bytes(wifi_config.key, sizeof(wifi_config.key), params->psk,
					  params->psk_length) < 0) {
			return -EINVAL;
		}

		wifi_config.key_len = params->psk_length;
		wifi_config.wpa_flags = FHOST_WPA_SSID_PREFER_WPA2_TO_WPA3;
		data->status.security = params->security;
		break;
	case WIFI_SECURITY_TYPE_SAE:
	case WIFI_SECURITY_TYPE_SAE_H2E:
	case WIFI_SECURITY_TYPE_SAE_AUTO:
		return -ENOTSUP;
	default:
		LOG_ERR("Unsupported security type: %d", params->security);
		return -EINVAL;
	}

	if (akm != NULL) {
		ret = qcr373_wifi_copy_bytes(wifi_config.akm_str, sizeof(wifi_config.akm_str),
					    (const uint8_t *)akm, strlen(akm));
		if (ret < 0) {
			return ret;
		}

		wifi_config.akm_len = strlen(wifi_config.akm_str);
	}

	if (!memcmp(params->bssid, (uint8_t[WIFI_MAC_ADDR_LEN]){ 0 }, WIFI_MAC_ADDR_LEN)) {
		bssid_str[0] = '\0';
	} else {
		qcr373_wifi_format_bssid(params->bssid, bssid_str, sizeof(bssid_str));
		ret = qcr373_wifi_copy_bytes(wifi_config.bssid_str, sizeof(wifi_config.bssid_str),
					    (const uint8_t *)bssid_str, strlen(bssid_str));
		if (ret < 0) {
			return ret;
		}
	}

	pmf_cfg = qcr373_wifi_mfp_to_pmf_cfg(params->mfp, encrypted);

	wifi_config.pmf_cfg = pmf_cfg;
	data->status.mfp = qcr373_wifi_pmf_cfg_to_mfp(pmf_cfg);
	wifi_config.use_dhcp = 0;
	wifi_config.quick_connect = 0;
	if (data->ps.wakeup_mode == WIFI_PS_WAKEUP_MODE_LISTEN_INTERVAL) {
		if (data->ps.listen_interval == 0U) {
			return -EINVAL;
		}

		ret = wifi_mgmr_sta_set_listen_itv(data->ps.listen_interval);
		if (ret != 0) {
			return -EIO;
		}

		wifi_config.listen_interval = data->ps.listen_interval;
	} else {
		ret = wifi_mgmr_sta_set_listen_itv(0U);
		if (ret != 0) {
			return -EIO;
		}

		wifi_config.listen_interval = 0U;
	}

	if (params->timeout > 0) {
		wifi_config.timeout_ms = params->timeout * MSEC_PER_SEC;
	}

	data->status.channel = params->channel == WIFI_CHANNEL_ANY ? 0U : params->channel;
	if (params->channel == WIFI_CHANNEL_ANY) {
		wifi_config.freq1 = phy_channel_to_freq(PHY_BAND_2G4, 0);
		wifi_config.freq2 = wifi_config.freq1;
	} else {
		uint8_t band = params->channel > 14U ? PHY_BAND_5G : PHY_BAND_2G4;

		wifi_config.freq1 = phy_channel_to_freq(band, params->channel);
		wifi_config.freq2 = 0U;
	}

	data->state = QCR373_STA_CONNECTING;
	data->status.connected = false;

	if (IS_ENABLED(CONFIG_SOC_WIFI_STA_RECONNECT)) {
		ret = wifi_mgmr_sta_autoconnect_enable();
		if (ret != 0) {
			data->state = QCR373_STA_STARTED;
			data->status.mfp = WIFI_MFP_DISABLE;
			return -EIO;
		}
	}

	ret = wifi_mgmr_sta_connect(&wifi_config);
	if (ret != 0) {
		data->state = QCR373_STA_STARTED;
		data->status.mfp = WIFI_MFP_DISABLE;
		return -EIO;
	}

	return 0;
}

static void qcr373_wifi_scan_item_cb(void *env, void *arg, wifi_mgmr_scan_item_t *item)
{
	struct net_if *iface = env;
	struct qcr373_wifi_runtime *data = arg;
	struct wifi_scan_result res = { 0 };
	size_t ssid_len;

	if (data == NULL || data->scan_cb == NULL || item == NULL) {
		return;
	}

	ssid_len = strnlen(item->ssid, WIFI_SSID_MAX_LEN);
	res.ssid_length = ssid_len;
	if (ssid_len != 0U) {
		memcpy(res.ssid, item->ssid, ssid_len);
	}
	res.ssid[ssid_len] = '\0';
	res.rssi = item->rssi;
	res.channel = item->channel;
	res.band = item->channel > 14U ? WIFI_FREQ_BAND_5_GHZ : WIFI_FREQ_BAND_2_4_GHZ;
	res.security = qcr373_wifi_security_to_zephyr(item->auth);
	memcpy(res.mac, item->bssid, WIFI_MAC_ADDR_LEN);
	res.mac_length = WIFI_MAC_ADDR_LEN;

	data->scan_cb(iface, 0, &res);

	/* Ensure notifications get delivered promptly. */
	k_yield();
}

static int qcr373_wifi_scan_complete(void)
{
	struct qcr373_wifi_runtime *data = qcr373_wifi_scan_runtime_get();
	struct net_if *iface;

	if (data == NULL || data->scan_cb == NULL) {
		return 0;
	}

	iface = qcr373_wifi_runtime_to_iface(data);
	if (iface == NULL) {
		data->scan_cb = NULL;
		return -EIO;
	}

	(void)wifi_mgmr_scan_ap_all(iface, data, qcr373_wifi_scan_item_cb);
	data->scan_cb(iface, 0, NULL);
	data->scan_cb = NULL;

	if (data == &qcr373_data && data->state == QCR373_STA_STARTED) {
		data->status.connected = false;
	}

	return 0;
}

static int qcr373_wifi_scan(const struct device *dev, struct net_if *iface,
				struct wifi_scan_params *params,
			   scan_result_cb_t cb)
{
	struct qcr373_wifi_runtime *data = dev->data;
	wifi_mgmr_scan_params_t config;

	if (!wifi_mgmr_is_ready()) {
		return -EAGAIN;
	}

	if (data != &qcr373_data) {
		return -ENOTSUP;
	}

	if (data->monitor_enabled) {
		return -EBUSY;
	}

	if (data->scan_cb != NULL) {
		return -EINPROGRESS;
	}

	memset(&config, 0, sizeof(config));
	data->scan_cb = cb;

	if (params != NULL) {
		size_t chan_count = 0U;

		config.passive = (params->scan_type == WIFI_SCAN_TYPE_PASSIVE);
		config.duration = config.passive ? params->dwell_time_passive :
						params->dwell_time_active;

		if (params->ssids[0] != NULL) {
			size_t ssid_len = strnlen(params->ssids[0], MGMR_SSID_LEN);

			memcpy(config.ssid_array, params->ssids[0], ssid_len);
			config.ssid_length = ssid_len;
		}

		for (size_t i = 0; i < ARRAY_SIZE(params->band_chan) &&
				   chan_count < ARRAY_SIZE(config.channels);
		     i++) {
			if (params->band_chan[i].channel == 0U) {
				continue;
			}

			config.channels[chan_count++] = params->band_chan[i].channel;
		}

		config.channels_cnt = chan_count;
	}

	if (wifi_mgmr_sta_scan(&config) != 0) {
		data->scan_cb = NULL;
		return -EAGAIN;
	}

	if (data->state == QCR373_STA_STOPPED) {
		data->state = QCR373_STA_STARTED;
	}

	return 0;
}

static int qcr373_wifi_set_power_save(const struct device *dev, struct net_if *iface,
				struct wifi_ps_params *params)
{
	struct qcr373_wifi_runtime *data = dev->data;
	int ret;

	if (!qcr373_wifi_is_sta_runtime(data)) {
		return qcr373_wifi_ps_fail(params, WIFI_PS_PARAM_FAIL_OPERATION_NOT_SUPPORTED,
					  -ENOTSUP);
	}

	switch (params->type) {
	case WIFI_PS_PARAM_STATE:
		if (!qcr373_wifi_is_sta_connected(data)) {
			return qcr373_wifi_ps_fail(params, WIFI_PS_PARAM_FAIL_DEVICE_NOT_CONNECTED,
						  -ENOTCONN);
		}

		ret = qcr373_wifi_apply_sta_ps(data, params->enabled);
		if (ret == -EINVAL) {
			return qcr373_wifi_ps_fail(params, WIFI_PS_PARAM_FAIL_UNSPECIFIED,
						  -EINVAL);
		}
		if (ret != 0) {
			return qcr373_wifi_ps_fail(params, WIFI_PS_PARAM_FAIL_CMD_EXEC_FAIL,
						  ret);
		}

		return 0;
	case WIFI_PS_PARAM_WAKEUP_MODE:
		if (params->wakeup_mode == WIFI_PS_WAKEUP_MODE_DTIM) {
			ret = wifi_mgmr_sta_set_listen_itv(0U);
			if (ret != 0) {
				return qcr373_wifi_ps_fail(params, WIFI_PS_PARAM_FAIL_CMD_EXEC_FAIL,
							  -EIO);
			}

			data->ps.wakeup_mode = WIFI_PS_WAKEUP_MODE_DTIM;
			return 0;
		}

		if (params->wakeup_mode == WIFI_PS_WAKEUP_MODE_LISTEN_INTERVAL) {
			if ((data->ps.listen_interval == 0U) ||
			    (data->ps.listen_interval > QCR373_WIFI_PS_LISTEN_INTERVAL_MAX)) {
				return qcr373_wifi_ps_fail(
					params,
					WIFI_PS_PARAM_LISTEN_INTERVAL_RANGE_INVALID,
					-EINVAL);
			}

			ret = wifi_mgmr_sta_set_listen_itv(data->ps.listen_interval);
			if (ret != 0) {
				return qcr373_wifi_ps_fail(params, WIFI_PS_PARAM_FAIL_CMD_EXEC_FAIL,
							  -EIO);
			}

			data->ps.wakeup_mode = WIFI_PS_WAKEUP_MODE_LISTEN_INTERVAL;
			return 0;
		}

		return qcr373_wifi_ps_fail(params,
					  WIFI_PS_PARAM_FAIL_OPERATION_NOT_SUPPORTED,
					  -ENOTSUP);
	case WIFI_PS_PARAM_LISTEN_INTERVAL:
		if ((params->listen_interval == 0U) ||
		    (params->listen_interval > QCR373_WIFI_PS_LISTEN_INTERVAL_MAX)) {
			return qcr373_wifi_ps_fail(params,
						  WIFI_PS_PARAM_LISTEN_INTERVAL_RANGE_INVALID,
						  -EINVAL);
		}

		data->ps.listen_interval = params->listen_interval;
		if (data->ps.wakeup_mode == WIFI_PS_WAKEUP_MODE_LISTEN_INTERVAL) {
			ret = wifi_mgmr_sta_set_listen_itv(data->ps.listen_interval);
			if (ret != 0) {
				return qcr373_wifi_ps_fail(params,
							  WIFI_PS_PARAM_FAIL_CMD_EXEC_FAIL,
							  -EIO);
			}
		}

		return 0;
	case WIFI_PS_PARAM_TIMEOUT:
		if (params->timeout_ms < QCR373_WIFI_PS_TIMEOUT_MIN_MS ||
		    params->timeout_ms > QCR373_WIFI_PS_TIMEOUT_MAX_MS) {
			return qcr373_wifi_ps_fail(params,
						  WIFI_PS_PARAM_FAIL_OPERATION_NOT_SUPPORTED,
						  -ENOTSUP);
		}

		ret = wifi_mgmr_sta_ps_active_time(params->timeout_ms);
		if (ret != 0) {
			return qcr373_wifi_ps_fail(params, WIFI_PS_PARAM_FAIL_CMD_EXEC_FAIL,
						  -EIO);
		}

		data->ps.timeout_ms = params->timeout_ms;
		return 0;
	case WIFI_PS_PARAM_MODE:
		if (params->mode != WIFI_PS_MODE_LEGACY) {
			return qcr373_wifi_ps_fail(params,
						  WIFI_PS_PARAM_FAIL_OPERATION_NOT_SUPPORTED,
						  -ENOTSUP);
		}

		data->ps.mode = WIFI_PS_MODE_LEGACY;
		return 0;
	case WIFI_PS_PARAM_EXIT_STRATEGY:
		if (params->exit_strategy != WIFI_PS_EXIT_CUSTOM_ALGO) {
			return qcr373_wifi_ps_fail(params,
						  WIFI_PS_PARAM_FAIL_OPERATION_NOT_SUPPORTED,
						  -ENOTSUP);
		}

		data->ps.exit_strategy = WIFI_PS_EXIT_CUSTOM_ALGO;
		return 0;
	default:
		return qcr373_wifi_ps_fail(params, WIFI_PS_PARAM_FAIL_OPERATION_NOT_SUPPORTED,
					  -ENOTSUP);
	}
}

static int qcr373_wifi_get_power_save_config(const struct device *dev, struct net_if *iface,
				struct wifi_ps_config *config)
{
	struct qcr373_wifi_runtime *data = dev->data;
	struct twt_status_info twt_status[WIFI_MAX_TWT_FLOWS];
	uint8_t twt_num = 0U;

	if (!qcr373_wifi_is_sta_runtime(data)) {
		return -ENOTSUP;
	}

	memset(config, 0, sizeof(*config));
	config->ps_params.enabled = qcr373_wifi_is_sta_connected(data) ? data->ps.enabled :
								 WIFI_PS_DISABLED;
	config->ps_params.listen_interval = data->ps.listen_interval;
	config->ps_params.wakeup_mode = data->ps.wakeup_mode;
	config->ps_params.mode = data->ps.mode;
	config->ps_params.timeout_ms = data->ps.timeout_ms;
	config->ps_params.exit_strategy = data->ps.exit_strategy;

	if (qcr373_wifi_is_sta_connected(data) &&
	    (wifi_mgmr_sta_twt_statusget(twt_status, &twt_num) == 0)) {
		config->num_twt_flows = MIN(twt_num, WIFI_MAX_TWT_FLOWS);
		for (int i = 0; i < config->num_twt_flows; i++) {
			qcr373_wifi_twt_flow_to_zephyr(&twt_status[i],
						      &config->twt_flows[i]);
		}
	}

	return 0;
}

static int qcr373_wifi_set_twt(const struct device *dev, struct net_if *iface,
				struct wifi_twt_params *params)
{
	struct qcr373_wifi_runtime *data = dev->data;

	if (!qcr373_wifi_is_sta_runtime(data)) {
		return qcr373_wifi_twt_fail(params,
					   WIFI_TWT_FAIL_OPERATION_NOT_SUPPORTED,
					   -ENOTSUP);
	}

	if (!qcr373_wifi_is_sta_connected(data)) {
		return qcr373_wifi_twt_fail(params,
					   WIFI_TWT_FAIL_DEVICE_NOT_CONNECTED,
					   -ENOTCONN);
	}

	switch (params->operation) {
	case WIFI_TWT_SETUP:
		return qcr373_wifi_twt_setup(params);
	case WIFI_TWT_TEARDOWN:
		return qcr373_wifi_twt_teardown(params);
	default:
		return qcr373_wifi_twt_fail(params,
					   WIFI_TWT_FAIL_OPERATION_NOT_SUPPORTED,
					   -ENOTSUP);
	}
}

static void qcr373_sta_wifi_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct qcr373_wifi_runtime *dev_data = dev->data;
	struct ethernet_context *eth_ctx = net_if_l2_data(iface);

	eth_ctx->eth_if_type = L2_ETH_IF_TYPE_WIFI;
	qcr373_wifi_ps_defaults_init(dev_data);

#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE)
	{
		struct wifi_nm_instance *nm = wifi_nm_get_instance("qcr373_wifi_nm");

		if (dev_data == &qcr373_data) {
			qcr373_wifi_iface = iface;
			dev_data->state = QCR373_STA_STOPPED;
			wifi_mgmr_sta_mac_get(dev_data->mac_addr);
			net_if_set_link_addr(iface, dev_data->mac_addr, WIFI_MAC_ADDR_LEN,
					     NET_LINK_ETHERNET);
			wifi_nm_register_mgd_type_iface(nm, WIFI_TYPE_STA, qcr373_wifi_iface);
		} else if (dev_data == &qcr373_ap_sta_data) {
			qcr373_wifi_iface_ap = iface;
			dev_data->state = QCR373_AP_STOPPED;
			wifi_mgmr_ap_mac_get(dev_data->mac_addr);
			net_if_set_link_addr(iface, dev_data->mac_addr, WIFI_MAC_ADDR_LEN,
					     NET_LINK_ETHERNET);
			wifi_nm_register_mgd_type_iface(nm, WIFI_TYPE_SAP, qcr373_wifi_iface_ap);
		}
	}
#else
	qcr373_wifi_iface = iface;
	dev_data->state = QCR373_STA_STOPPED;
	wifi_mgmr_sta_mac_get(dev_data->mac_addr);
	net_if_set_link_addr(iface, dev_data->mac_addr, WIFI_MAC_ADDR_LEN, NET_LINK_ETHERNET);
#endif

	ethernet_init(iface);
	net_if_carrier_off(iface);
}

int qcr373_wifi_dev_init(const struct device *dev)
{
	int ret;

	ARG_UNUSED(dev);

	ret = qcr373_rf_init();
	if (ret != 0) {
		return ret;
	}

	if (IS_ENABLED(CONFIG_QCR373_WIFI_STA_AUTO_DHCPV4)) {
		net_mgmt_init_event_callback(&qcr373_dhcp_cb, qcr373_net_mgmt_event_handler,
					     DHCPV4_MASK);
		net_mgmt_add_event_callback(&qcr373_dhcp_cb);
	}

	return 0;
}

static int qcr373_wifi_ap_enable(const struct device *dev, struct net_if *iface,
				struct wifi_connect_req_params *params)
{
	struct qcr373_wifi_runtime *data = dev->data;
	wifi_mgmr_ap_params_t config;
	char ssid[WIFI_SSID_MAX_LEN + 1] = { 0 };
	char key[WIFI_PSK_MAX_LEN + 1] = { 0 };
	const char *akm = qcr373_wifi_security_to_akm(params->security);
	const uint8_t *password = params->psk;
	size_t password_len = params->psk_length;
	bool secure_ap = true;

	if (!wifi_mgmr_is_ready()) {
		return -EAGAIN;
	}

	if (qcr373_data.monitor_enabled) {
		return -EBUSY;
	}

	memset(&config, 0, sizeof(config));

	if (qcr373_wifi_copy_bytes(ssid, sizeof(ssid), params->ssid, params->ssid_length) < 0) {
		return -EINVAL;
	}

	if (qcr373_wifi_copy_bytes(data->status.ssid, sizeof(data->status.ssid), params->ssid,
				  params->ssid_length) < 0) {
		return -EINVAL;
	}

	config.ssid = ssid;
	data->status.channel = params->channel == WIFI_CHANNEL_ANY ? 6U : params->channel;

	switch (params->security) {
	case WIFI_SECURITY_TYPE_NONE:
		config.key = NULL;
		secure_ap = false;
		data->status.security = WIFI_SECURITY_TYPE_NONE;
		break;
	case WIFI_SECURITY_TYPE_WPA_PSK:
	case WIFI_SECURITY_TYPE_PSK:
	case WIFI_SECURITY_TYPE_PSK_SHA256:
	case WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL:
		break;
	case WIFI_SECURITY_TYPE_SAE:
	case WIFI_SECURITY_TYPE_SAE_H2E:
	case WIFI_SECURITY_TYPE_SAE_AUTO:
		return -ENOTSUP;
	default:
		return -EINVAL;
	}

	if (secure_ap) {
		if (password_len == 0U) {
			return -EINVAL;
		}

		if (qcr373_wifi_copy_bytes(key, sizeof(key), password, password_len) < 0) {
			return -EINVAL;
		}

		if (qcr373_wifi_copy_bytes(data->status.key, sizeof(data->status.key), password,
					  password_len) < 0) {
			return -EINVAL;
		}

		config.key = key;
	}

	config.akm = (char *)akm;
	data->status.security = params->security;
	config.channel = data->status.channel;
	config.use_dhcpd = false;
	config.hidden_ssid = params->ignore_broadcast_ssid;

	switch (params->bandwidth) {
	case WIFI_FREQ_BANDWIDTH_20MHZ:
		config.type = 0U;
		wifi_mgmr_set_ht40_enable(0U);
		break;
	case WIFI_FREQ_BANDWIDTH_40MHZ:
		config.type = 1U;
		wifi_mgmr_set_ht40_enable(1U);
		break;
	case WIFI_FREQ_BANDWIDTH_UNKNOWN:
		config.type = 0U;
		wifi_mgmr_set_ht40_enable(0U);
		break;
	default:
		return -ENOTSUP;
	}

	if (wifi_mgmr_ap_start(&config) != 0) {
		return -EIO;
	}

	return 0;
}

static int qcr373_wifi_ap_disable(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(dev);

	if (!wifi_mgmr_is_ready()) {
		return -EAGAIN;
	}

	if (wifi_mgmr_ap_stop() != 0) {
		return -EAGAIN;
	}

	return 0;
}

static int qcr373_wifi_status(const struct device *dev, struct net_if *iface,
				struct wifi_iface_status *status)
{
	struct qcr373_wifi_runtime *data = dev->data;

	if (!wifi_mgmr_is_ready()) {
		return -EAGAIN;
	}

	memset(status, 0, sizeof(*status));

	switch (data->state) {
	case QCR373_STA_STOPPED:
	case QCR373_AP_STOPPED:
		status->state = WIFI_STATE_INACTIVE;
		break;
	case QCR373_STA_STARTED:
	case QCR373_STA_MONITOR:
		status->state = data->scan_cb != NULL ? WIFI_STATE_SCANNING : WIFI_STATE_DISCONNECTED;
		break;
	case QCR373_STA_CONNECTING:
		status->state = WIFI_STATE_ASSOCIATING;
		break;
	case QCR373_STA_DISCONNECTING:
		status->state = WIFI_STATE_DISCONNECTED;
		break;
	case QCR373_STA_CONNECTED:
		status->state = WIFI_STATE_COMPLETED;
		break;
	case QCR373_AP_STARTED:
	case QCR373_AP_CONNECTED:
		status->state = WIFI_SAP_IFACE_ENABLED;
		break;
	case QCR373_AP_DISCONNECTED:
		status->state = WIFI_SAP_IFACE_ENABLED;
		break;
	default:
		status->state = WIFI_STATE_UNKNOWN;
		break;
	}

	memcpy(status->ssid, data->status.ssid, sizeof(data->status.ssid));
	status->ssid_len = strnlen(data->status.ssid, WIFI_SSID_MAX_LEN);
	status->band = WIFI_FREQ_BAND_2_4_GHZ;
	status->link_mode = WIFI_LINK_MODE_UNKNOWN;
	status->mfp = data->status.connected ? data->status.mfp : WIFI_MFP_DISABLE;
	status->security = data->status.security;

	if (data == &qcr373_data) {
		int phy_mode;
		uint8_t channel;
		wifi_mgmr_connect_ind_stat_info_t wifi_mgmr_ind_stat = { 0 };

		status->iface_mode = WIFI_MODE_INFRA;
		wifi_mgmr_sta_rssi_get(&status->rssi);
		wifi_mgmr_sta_get_bssid((uint8_t *)status->bssid);

		if (status->state == WIFI_STATE_COMPLETED) {
			if (wifi_mgmr_sta_channel_get(&channel) == 0) {
				status->channel = channel;
			}
		} else if (data->monitor_enabled) {
			status->channel = data->monitor_channel;
		}

		status->band = status->channel > 14U ? WIFI_FREQ_BAND_5_GHZ :
							WIFI_FREQ_BAND_2_4_GHZ;
		phy_mode = wifi_mgmr_get_mode(0U);
		status->link_mode = qcr373_wifi_link_mode_from_phy(phy_mode);
		status->dtim_period = 0U;
		status->beacon_interval = 0U;
		status->twt_capable =
			(status->state == WIFI_STATE_COMPLETED) &&
			(status->link_mode >= WIFI_6) &&
			(wifi_mgmr_twt_support() == 1);
		status->current_phy_tx_rate = 0.0f;

		if (wifi_mgmr_sta_connect_ind_stat_get(&wifi_mgmr_ind_stat) == 0) {
			status->security = qcr373_wifi_security_to_zephyr(wifi_mgmr_ind_stat.security);
		}

#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE)
	} else if (data == &qcr373_ap_sta_data) {
		int phy_mode;
		wifi_mgmr_ap_info_t ap = { 0 };

		status->iface_mode = WIFI_MODE_AP;
		memcpy(status->bssid, data->mac_addr, WIFI_MAC_ADDR_LEN);
		status->channel = data->status.channel;
		status->band = status->channel > 14U ? WIFI_FREQ_BAND_5_GHZ :
							WIFI_FREQ_BAND_2_4_GHZ;

		phy_mode = wifi_mgmr_get_mode(1U);
		status->link_mode = qcr373_wifi_link_mode_from_phy(phy_mode);
		status->dtim_period = 2U;
		status->beacon_interval = 100U;
		status->twt_capable = false;
		status->current_phy_tx_rate = 0.0f;

		if (wifi_mgmr_get_ap_info(&ap) == 0) {
			status->security = qcr373_wifi_security_to_zephyr(ap.ucSecurity);
		}
#endif
	} else {
		status->iface_mode = WIFI_MODE_UNKNOWN;
	}

	return 0;
}

#if defined(CONFIG_NET_STATISTICS_WIFI)
static int qcr373_wifi_stats(const struct device *dev, struct net_if *iface,
				struct net_stats_wifi *stats)
{
	struct qcr373_wifi_runtime *data = dev->data;

	*stats = data->stats;
	stats->overrun_count = data->stats.errors.rx + data->stats.errors.tx;

	return 0;
}

static int qcr373_wifi_reset_stats(const struct device *dev, struct net_if *iface)
{
	struct qcr373_wifi_runtime *data = dev->data;

	memset(&data->stats, 0, sizeof(data->stats));
	data->monitor_rx_count = 0U;
	data->monitor_rx_dropped = 0U;

	return 0;
}
#endif

static int qcr373_wifi_mode(const struct device *dev, struct net_if *iface,
				struct wifi_mode_info *mode)
{
	struct qcr373_wifi_runtime *data = dev->data;
	int ret;

	if (data != &qcr373_data || mode == NULL) {
		return -ENOTSUP;
	}

	if (mode->oper == WIFI_MGMT_GET) {
		mode->mode = data->monitor_enabled ? WIFI_MONITOR_MODE : WIFI_STA_MODE;
		return 0;
	}

	if ((mode->mode != WIFI_STA_MODE) && (mode->mode != WIFI_MONITOR_MODE)) {
		return -ENOTSUP;
	}

	if (mode->mode == WIFI_MONITOR_MODE) {
		if (data->scan_cb != NULL || qcr373_wifi_state_active(data->state)
#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE)
		    || qcr373_wifi_state_active(qcr373_ap_sta_data.state)
#endif
		) {
			LOG_ERR("Cannot enable monitor mode while Wi-Fi is scanning, connected or AP is active");
			return -EBUSY;
		}

		if (data->monitor_filter == 0U) {
			data->monitor_filter = QCR373_MONITOR_DEFAULT_FILTER;
		}

		ret = qcr373_wifi_monitor_enable(data);
		if (ret != 0) {
			return ret;
		}

		return 0;
	}

	ret = qcr373_wifi_monitor_disable(data);
	if (ret != 0) {
		return ret;
	}

	return 0;
}

static int qcr373_wifi_channel(const struct device *dev, struct net_if *iface,
				struct wifi_channel_info *channel)
{
	struct qcr373_wifi_runtime *data = dev->data;
	enum wifi_frequency_bands band;
	uint16_t freq;

	if (data != &qcr373_data || channel == NULL) {
		return -ENOTSUP;
	}

	if (channel->oper == WIFI_MGMT_GET) {
		channel->channel = data->monitor_channel == 0U ? QCR373_MONITOR_DEFAULT_CHANNEL :
								  data->monitor_channel;
		channel->band = data->monitor_band == WIFI_FREQ_BAND_UNKNOWN ?
				      WIFI_FREQ_BAND_2_4_GHZ :
				      data->monitor_band;
		return 0;
	}

	if (data->scan_cb != NULL ||
	    (!data->monitor_enabled && qcr373_wifi_state_active(data->state))) {
		return -EBUSY;
	}

#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE)
	if (qcr373_wifi_state_active(qcr373_ap_sta_data.state)) {
		return -EBUSY;
	}
#endif

	band = channel->band;
	if (band == WIFI_FREQ_BAND_UNKNOWN) {
		band = channel->channel > 14U ? WIFI_FREQ_BAND_5_GHZ : WIFI_FREQ_BAND_2_4_GHZ;
	}

	freq = qcr373_wifi_channel_to_freq(channel->channel, band);
	if (freq == 0U) {
		return -EINVAL;
	}

	data->monitor_channel = channel->channel;
	data->monitor_band = band;

	if (data->monitor_enabled) {
		return qcr373_wifi_monitor_enable(data);
	}

	return 0;
}

static int qcr373_wifi_filter(const struct device *dev, struct net_if *iface,
				struct wifi_filter_info *filter)
{
	struct qcr373_wifi_runtime *data = dev->data;
	uint8_t supported_filters = WIFI_PACKET_FILTER_ALL | WIFI_PACKET_FILTER_MGMT |
				    WIFI_PACKET_FILTER_DATA | WIFI_PACKET_FILTER_CTRL;

	if (data != &qcr373_data || filter == NULL) {
		return -ENOTSUP;
	}

	if (filter->oper == WIFI_MGMT_GET) {
		filter->filter = data->monitor_filter == 0U ? QCR373_MONITOR_DEFAULT_FILTER :
							       data->monitor_filter;
		filter->buffer_size = data->monitor_buffer_size;
		return 0;
	}

	if ((filter->filter & ~supported_filters) != 0U) {
		return -EINVAL;
	}

	if (filter->filter != 0U) {
		data->monitor_filter = filter->filter;
	}

	data->monitor_buffer_size = filter->buffer_size;
	return 0;
}

static void qcr373_wifi_handle_sta_connect_event(void *event_data)
{
	ARG_UNUSED(event_data);

	qcr373_data.state = QCR373_STA_CONNECTED;
	qcr373_data.status.connected = true;

#if defined(CONFIG_QCR373_WIFI_STA_AUTO_DHCPV4)
	net_dhcpv4_start(qcr373_wifi_iface);
#else
	wifi_mgmt_raise_connect_result_event(qcr373_wifi_iface, 0);
#endif
}

static void qcr373_wifi_handle_sta_disconnect_event(void *event_data)
{
	uint8_t reason = (uint32_t)event_data;
	bool disconnecting = qcr373_data.state == QCR373_STA_DISCONNECTING;

	qcr373_data.status.connected = false;
	qcr373_data.status.mfp = WIFI_MFP_DISABLE;
	qcr373_data.ps.enabled = WIFI_PS_DISABLED;

	if (qcr373_data.state == QCR373_STA_CONNECTED || disconnecting) {
#if defined(CONFIG_QCR373_WIFI_STA_AUTO_DHCPV4)
		net_dhcpv4_stop(qcr373_wifi_iface);
#endif
		wifi_mgmt_raise_disconnect_result_event(qcr373_wifi_iface, 0);
	} else {
		wifi_mgmt_raise_disconnect_result_event(qcr373_wifi_iface, -1);
	}

	switch (reason) {
	case 2:  /* WIFI_REASON_AUTH_EXPIRE */
	case 14: /* WIFI_REASON_MIC_FAILURE */
	case 15: /* WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT */
	case 202: /* WIFI_REASON_AUTH_FAIL */
	case 204: /* WIFI_REASON_HANDSHAKE_TIMEOUT */
		LOG_DBG("STA authentication failure: %u", reason);
		break;
	case 201: /* WIFI_REASON_NO_AP_FOUND */
		LOG_DBG("AP not found");
		break;
	default:
		LOG_DBG("Disconnect reason: %u", reason);
		break;
	}

	if (disconnecting) {
		qcr373_data.state = QCR373_STA_STARTED;
	} else if (IS_ENABLED(CONFIG_SOC_WIFI_STA_RECONNECT) && reason != 8U) {
		qcr373_data.state = QCR373_STA_CONNECTING;
		wifi_mgmr_sta_autoconnect_enable();
	} else {
		qcr373_data.state = QCR373_STA_STARTED;
	}
}

#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE)
static void qcr373_wifi_ap_sta_cache_reset(void)
{
	memset(qcr373_ap_sta_cache, 0, sizeof(qcr373_ap_sta_cache));
	memset(qcr373_ap_sta_cache_valid, 0, sizeof(qcr373_ap_sta_cache_valid));
}

static void qcr373_wifi_ap_sta_info_init(struct wifi_ap_sta_info *sta_info,
					const struct wifi_sta_basic_info *stai)
{
	memset(sta_info, 0, sizeof(*sta_info));

	sta_info->link_mode = WIFI_LINK_MODE_UNKNOWN;
	sta_info->twt_capable = false;
	sta_info->mac_length = WIFI_MAC_ADDR_LEN;
	memcpy(sta_info->mac, stai->sta_mac, WIFI_MAC_ADDR_LEN);
}

static void qcr373_wifi_handle_ap_connect_event(void *event_data)
{
	uint8_t idx = (uint32_t)event_data;
	struct wifi_sta_basic_info stai = { 0 };
	struct wifi_ap_sta_info sta_info = { 0 };

	if (idx >= ARRAY_SIZE(qcr373_ap_sta_cache) ||
	    wifi_mgmr_ap_sta_info_get(&stai, idx) != 0 || !stai.is_used) {
		LOG_WRN("AP station add event has no station info for index %u", idx);
		return;
	}

	qcr373_wifi_ap_sta_info_init(&sta_info, &stai);
	qcr373_ap_sta_cache[idx] = sta_info;
	qcr373_ap_sta_cache_valid[idx] = true;

	wifi_mgmt_raise_ap_sta_connected_event(qcr373_wifi_iface_ap, &sta_info);
}

static void qcr373_wifi_handle_ap_disconnect_event(void *event_data)
{
	uint8_t idx = (uint32_t)event_data;
	struct wifi_ap_sta_info sta_info = { 0 };

	if (idx >= ARRAY_SIZE(qcr373_ap_sta_cache) || !qcr373_ap_sta_cache_valid[idx]) {
		LOG_WRN("AP station delete event has no cached station info for index %u", idx);
	} else {
		sta_info = qcr373_ap_sta_cache[idx];
		memset(&qcr373_ap_sta_cache[idx], 0, sizeof(qcr373_ap_sta_cache[idx]));
		qcr373_ap_sta_cache_valid[idx] = false;
	}

	wifi_mgmt_raise_ap_sta_disconnected_event(qcr373_wifi_iface_ap, &sta_info);
}
#endif

void qcr373_wifi_event_handler(uint32_t code, uint32_t code1)
{
#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE)
	struct net_if *iface_ap = qcr373_wifi_iface_ap;
	struct qcr373_wifi_runtime *ap_data = &qcr373_ap_sta_data;
#else
	struct net_if *iface_ap = qcr373_wifi_iface;
	struct qcr373_wifi_runtime *ap_data = &qcr373_data;
#endif

	switch (code) {
	case CODE_WIFI_ON_INIT_DONE:
		LOG_DBG("Wi-Fi init done");
		break;
	case CODE_WIFI_ON_MGMR_DONE:
		LOG_DBG("Wi-Fi manager ready");
		break;
	case CODE_WIFI_ON_SCAN_DONE:
		LOG_DBG("Wi-Fi scan done");
		(void)qcr373_wifi_scan_complete();
		break;
	case CODE_WIFI_ON_CONNECTED:
		LOG_DBG("Wi-Fi connected");
#if defined(CONFIG_SOC_WIFI_DEBUG_PRINT)
		mm_sec_keydump();
#endif
		qcr373_wifi_handle_sta_connect_event((void *)code1);
		break;
	case CODE_WIFI_ON_GOT_IP:
		LOG_DBG("Wi-Fi got IPv4");
		break;
	case CODE_WIFI_ON_DISCONNECT:
		LOG_DBG("Wi-Fi disconnected");
		qcr373_wifi_handle_sta_disconnect_event((void *)code1);
		break;
	case CODE_WIFI_ON_AP_STARTED:
		LOG_DBG("AP started");
		ap_data->state = QCR373_AP_STARTED;
		ap_data->status.connected = false;
#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE)
		qcr373_wifi_ap_sta_cache_reset();
#endif
#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE) && defined(CONFIG_NET_DHCPV4_SERVER)
		if (qcr373_wifi_ap_ipv4_config(iface_ap) != 0) {
			wifi_mgmt_raise_ap_enable_result_event(iface_ap, WIFI_STATUS_AP_FAIL);
			break;
		}
#endif
		net_eth_carrier_on(iface_ap);
		wifi_mgmt_raise_ap_enable_result_event(iface_ap, WIFI_STATUS_AP_SUCCESS);
		break;
	case CODE_WIFI_ON_AP_STOPPED:
		LOG_DBG("AP stopped");
		ap_data->state = QCR373_AP_STOPPED;
		ap_data->status.connected = false;
#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE) && defined(CONFIG_NET_DHCPV4_SERVER)
		qcr373_wifi_ap_ipv4_unconfig(iface_ap);
#endif
		net_eth_carrier_off(iface_ap);
		wifi_mgmt_raise_ap_disable_result_event(iface_ap, WIFI_STATUS_AP_SUCCESS);
		break;
#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE)
	case CODE_WIFI_ON_AP_STA_ADD:
		LOG_DBG("AP station added: %u", code1);
		ap_data->state = QCR373_AP_CONNECTED;
		ap_data->status.connected = true;
		qcr373_wifi_handle_ap_connect_event((void *)code1);
		break;
	case CODE_WIFI_ON_AP_STA_DEL:
		LOG_DBG("AP station removed: %u", code1);
		ap_data->state = QCR373_AP_DISCONNECTED;
		ap_data->status.connected = false;
		qcr373_wifi_handle_ap_disconnect_event((void *)code1);
		break;
#endif
	default:
		LOG_DBG("Unhandled Wi-Fi event: %u", code);
		break;
	}
}

const struct wifi_mgmt_ops qcr373_wifi_mgmt = {
	.scan = qcr373_wifi_scan,
	.connect = qcr373_wifi_connect,
	.disconnect = qcr373_wifi_disconnect,
	.ap_enable = qcr373_wifi_ap_enable,
	.ap_disable = qcr373_wifi_ap_disable,
	.iface_status = qcr373_wifi_status,
	.set_power_save = qcr373_wifi_set_power_save,
	.get_power_save_config = qcr373_wifi_get_power_save_config,
	.set_twt = qcr373_wifi_set_twt,
#if defined(CONFIG_NET_STATISTICS_WIFI)
	.get_stats = qcr373_wifi_stats,
	.reset_stats = qcr373_wifi_reset_stats,
#endif
	.filter = qcr373_wifi_filter,
	.mode = qcr373_wifi_mode,
	.channel = qcr373_wifi_channel,
};

const struct net_wifi_mgmt_offload qcr373_api = {
	.wifi_iface.iface_api.init = qcr373_sta_wifi_init,
	.wifi_iface.send = qcr373_wifi_send,
	.wifi_mgmt_api = &qcr373_wifi_mgmt,
};

static int qcr373_wifi_dev_init_pri(const struct device *dev)
{
	return qcr373_wifi_dev_init(dev);
}

NET_DEVICE_DT_INST_DEFINE(0, qcr373_wifi_dev_init_pri, NULL, &qcr373_data, NULL,
			  CONFIG_WIFI_INIT_PRIORITY, &qcr373_api, ETHERNET_L2,
			  NET_L2_GET_CTX_TYPE(ETHERNET_L2), NET_ETH_MTU);

#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE)
NET_DEVICE_DT_INST_DEFINE(1, NULL, NULL, &qcr373_ap_sta_data, NULL, CONFIG_WIFI_INIT_PRIORITY,
			  &qcr373_api, ETHERNET_L2, NET_L2_GET_CTX_TYPE(ETHERNET_L2),
			  NET_ETH_MTU);

DEFINE_WIFI_NM_INSTANCE(qcr373_wifi_nm, &qcr373_wifi_mgmt);

CONNECTIVITY_WIFI_MGMT_BIND(Z_DEVICE_DT_DEV_ID(DT_DRV_INST(0)));
#endif

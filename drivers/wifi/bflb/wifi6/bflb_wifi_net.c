/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT bflb_wifi6

#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/queue.h>

#include <zephyr/toolchain.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_stats.h>
#include <zephyr/net/wifi.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

#define IOVEC_DEFINED
#include <assert.h>
#include <wl_api.h>
#include "timeout.h"
#include "macsw_config.h"
#include "macsw_config_shim.h"
#include "macsw_plat.h"
#include "mac_types.h"
#include "mac_frame.h"
#include "ieee80211.h"
#include "phy.h"
#include "macsw.h"
#include "wl80211.h"
#include "wl80211_mac.h"
#include "wl80211_platform.h"
#include <zephyr/net/wifi_nm.h>

#include "bflb_wifi.h"
#include "bflb_wifi_scan.h"
#include "bflb_wifi_mgmt.h"
#include "bflb_wifi_wpa_supp.h"

LOG_MODULE_REGISTER(bflb_wifi, CONFIG_WIFI_LOG_LEVEL);

#define BFLB_WIFI_MACSW_INIT_TIMEOUT_MS 2000
#define BFLB_WIFI_TX_TIMEOUT_MS         1000
#define BFLB_WIFI_EVT_CODE_MASK         0xFFFFU

#define BFLB_STA_KEEPALIVE_PERIOD_S 60
/* Local Experimental Ethertype 1 (IEEE Std 802) - private to this link. */
#define BFLB_KEEPALIVE_ETHERTYPE    0x88B5
#define BFLB_KEEPALIVE_PAYLOAD_LEN  6

#define EAPOL_TYPE_KEY     3
#define EAPOL_KEY_INFO_OFF 5
#define EAPOL_MIN_KEY_LEN  (EAPOL_KEY_INFO_OFF + 2)
#define EAPOL_KI_INSTALL   BIT(8)
#define EAPOL_KI_SECURE    BIT(9)

#include "bflb_wifi_blob_api.h"

struct bflb_wifi_event {
	int code;
	int value;
	uint8_t mac[WIFI_MAC_ADDR_LEN];
};

struct tx_buf {
	void (*cb)(void *opaque, bool is_success);
	void *opaque;
	struct wl80211_mac_tx_desc desc;
	uint8_t payload[];
} __aligned(sizeof(uint32_t));

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1,
	     "Only one bflb,wifi6 instance supported");

struct bflb_wifi_dev wl80211_dev;
static struct k_work event_work;
static struct k_work_delayable keepalive_work;
K_MSGQ_DEFINE(wifi_event_msgq, sizeof(struct bflb_wifi_event), 16, 4);
static K_SEM_DEFINE(eapol_msg4_sem, 0, 1);
static K_SEM_DEFINE(tx_pending_sem, CONFIG_WIFI_BFLB_WIFI6_TX_MAX_PENDING,
		    CONFIG_WIFI_BFLB_WIFI6_TX_MAX_PENDING);

/* picolibc memcpy uses byte loads on WRAM -- 23 cyc/byte; word-aligned copy: 6 cyc/byte */
static void __noinline wram_copy(void *dst, const void *src, size_t len)
{
	const volatile uint32_t *s = (const volatile uint32_t *)src;
	uint32_t *d = (uint32_t *)dst;
	size_t words = len / sizeof(uint32_t);
	size_t tail = len % sizeof(uint32_t);

	while (words >= 4) {
		uint32_t w0 = s[0], w1 = s[1], w2 = s[2], w3 = s[3];

		d[0] = w0;
		d[1] = w1;
		d[2] = w2;
		d[3] = w3;
		s += 4;
		d += 4;
		words -= 4;
	}
	while (words--) {
		*d++ = *s++;
	}
	if (tail != 0) {
		uint8_t *dst_byte = (uint8_t *)d;
		const volatile uint8_t *src_byte = (const volatile uint8_t *)s;

		while (tail--) {
			*dst_byte++ = *src_byte++;
		}
	}
}

/* Statistics helpers (conditional) */

#if defined(CONFIG_NET_STATISTICS_WIFI)
static void stats_count_rx(struct bflb_wifi_dev *wdev, struct net_eth_hdr *hdr, uint32_t len)
{
	wdev->stats.pkts.rx++;
	wdev->stats.bytes.received += len;

	if (net_eth_is_addr_broadcast(&hdr->dst)) {
		wdev->stats.broadcast.rx++;
	} else if (net_eth_is_addr_multicast(&hdr->dst)) {
		wdev->stats.multicast.rx++;
	} else {
		wdev->stats.unicast.rx++;
	}
}

static void stats_count_tx(struct bflb_wifi_dev *wdev, struct net_eth_hdr *hdr, uint32_t len)
{
	wdev->stats.pkts.tx++;
	wdev->stats.bytes.sent += len;

	if (net_eth_is_addr_broadcast(&hdr->dst)) {
		wdev->stats.broadcast.tx++;
	} else if (net_eth_is_addr_multicast(&hdr->dst)) {
		wdev->stats.multicast.tx++;
	} else {
		wdev->stats.unicast.tx++;
	}
}

#define STATS_RX(wdev, eth, len) stats_count_rx((wdev), (eth), (len))
#define STATS_TX(wdev, eth, len) stats_count_tx((wdev), (eth), (len))
#define STATS_RX_ERR(wdev)       ((wdev)->stats.errors.rx++)
#define STATS_TX_ERR(wdev)       ((wdev)->stats.errors.tx++)
#define STATS_OVERRUN(wdev)      ((wdev)->stats.overrun_count++)
#else
#define STATS_RX(wdev, eth, len) ((void)0)
#define STATS_TX(wdev, eth, len) ((void)0)
#define STATS_RX_ERR(wdev)       ((void)0)
#define STATS_TX_ERR(wdev)       ((void)0)
#define STATS_OVERRUN(wdev)      ((void)0)
#endif

static void eapol_msg4_tx_done(void *opaque, bool is_success)
{
	ARG_UNUSED(opaque);

	if (!is_success) {
		LOG_WRN("EAPOL msg 4 not acknowledged");
	}
	k_sem_give(&eapol_msg4_sem);
}

/* Data path: opaque is wdev for unicast frames, NULL for group frames */
static void data_tx_done(void *opaque, bool is_success)
{
	struct bflb_wifi_dev *wdev = opaque;

	if (wdev != NULL && !is_success) {
		STATS_TX_ERR(wdev);
	}
	k_sem_give(&tx_pending_sem);
}

/* Called by firmware from wifi task when 802.11 TX completes */
static void tx_done_cb(void *opaque, bool is_success)
{
	struct tx_buf *buf = opaque;
	void (*cb)(void *opaque, bool is_success) = buf->cb;
	void *cb_opaque = buf->opaque;

	wl80211_platform_free_wram(buf);

	if (cb != NULL) {
		cb(cb_opaque, is_success);
	}
}

static struct tx_buf *tx_buf_alloc(size_t len, void (*cb)(void *opaque, bool is_success),
				   void *opaque)
{
	struct tx_buf *buf = wl80211_platform_malloc_wram(sizeof(*buf) + len);

	if (buf != NULL) {
		memset(buf, 0, sizeof(*buf));
		buf->cb = cb;
		buf->opaque = opaque;
	}

	return buf;
}

/* Frees buf on failure, without calling its callback */
static int tx_buf_submit(uint8_t vif, struct tx_buf *buf, size_t len, unsigned int flags)
{
	struct iovec seg = {.iov_base = buf->payload, .iov_len = len};

	if (wl80211_mac_tx(vif, (void *)&buf->desc, flags, &seg, 1, tx_done_cb, buf) != 0) {
		wl80211_platform_free_wram(buf);
		return -EIO;
	}

	return 0;
}

static void keepalive_work_handler(struct k_work *work)
{
	struct bflb_wifi_dev *wdev = &wl80211_dev;
	struct {
		struct net_eth_hdr eth;
		uint8_t payload[BFLB_KEEPALIVE_PAYLOAD_LEN];
	} __packed frame = {0};
	struct net_linkaddr *la;
	int ret;

	ARG_UNUSED(work);

	if (wdev->iface == NULL || !net_if_is_carrier_ok(wdev->iface)) {
		return;
	}

	if (wl80211_sta_get_bssid(frame.eth.dst.addr) != 0) {
		goto resched;
	}
	la = net_if_get_link_addr(wdev->iface);
	memcpy(frame.eth.src.addr, la->addr, sizeof(frame.eth.src.addr));
	frame.eth.type = net_htons(BFLB_KEEPALIVE_ETHERTYPE);

	ret = wl80211_output_raw(WL80211_VIF_STA, &frame, sizeof(frame), 0, NULL, NULL);
	if (ret != 0) {
		LOG_DBG("keepalive TX failed: %d", ret);
	}

resched:
	k_work_reschedule(&keepalive_work, K_SECONDS(BFLB_STA_KEEPALIVE_PERIOD_S));
}

static void handle_disconnect_event(struct bflb_wifi_dev *wdev, int value)
{
	uint16_t reason_code = value & BFLB_WIFI_EVT_CODE_MASK;

	LOG_DBG("Disconnected (reason=%u)", reason_code);

	k_work_cancel_delayable(&keepalive_work);

	if (!net_if_is_carrier_ok(wdev->iface)) {
		return;
	}

	if (wl80211_glb.connecting != 0 || wl80211_glb.authenticating != 0) {
		return;
	}

	net_if_carrier_off(wdev->iface);
	wifi_mgmt_raise_disconnect_result_event(wdev->iface, reason_code);
}

static void event_work_handler(struct k_work *work)
{
	struct bflb_wifi_dev *wdev = &wl80211_dev;
	struct bflb_wifi_event evt;

	ARG_UNUSED(work);

	while (k_msgq_get(&wifi_event_msgq, &evt, K_NO_WAIT) == 0) {
		if (wdev->iface == NULL) {
			continue;
		}

		switch (evt.code) {
		case WL80211_EVT_SCAN_DONE:
			LOG_DBG("Scan done");
			bflb_wifi_deliver_scan_results(wdev);
			bflb_wpa_supp_scan_done_event();
			break;

		case WL80211_EVT_STA_CONNECTED:
			LOG_DBG("Connected");
			wl80211_mac_set_ps_mode(0);
			k_work_reschedule(&keepalive_work, K_SECONDS(BFLB_STA_KEEPALIVE_PERIOD_S));
			net_if_carrier_on(wdev->iface);
			bflb_wpa_supp_sta_connected_event();
			break;

		case WL80211_EVT_STA_DISCONNECTED:
			handle_disconnect_event(wdev, evt.value);
			break;

		case WL80211_EVT_AP_STARTED:
			LOG_DBG("AP started");
			wdev->ap_enabled = true;
			net_if_carrier_on(wdev->iface);
			if (wdev->ap_security == WIFI_SECURITY_TYPE_NONE) {
				int i;

				for (i = 0; i < ARRAY_SIZE(wl80211_glb.aid_list); i++) {
					wl80211_mac_ctrl_port(i, 1);
				}
			}
			break;

		case WL80211_EVT_AP_STOPPED:
			LOG_DBG("AP stopped");
			wdev->ap_enabled = false;
			net_if_carrier_off(wdev->iface);
			break;

		case WL80211_EVT_AP_STA_ADDED:
			break;

		case WL80211_EVT_AP_STA_DEL: {
			struct wifi_ap_sta_info sta_info = {0};
			bool valid_sta;

			memcpy(sta_info.mac, evt.mac, WIFI_MAC_ADDR_LEN);
			sta_info.mac_length = WIFI_MAC_ADDR_LEN;
			valid_sta = !net_eth_is_addr_unspecified(
					(struct net_eth_addr *)sta_info.mac);
			if (valid_sta) {
				wifi_mgmt_raise_ap_sta_disconnected_event(wdev->iface, &sta_info);
			}
			break;
		}

		default:
			LOG_DBG("Unhandled event %d", evt.code);
			break;
		}
	}
}

static int bflb_wifi_eapol_msg_num(const uint8_t *eapol, size_t len)
{
	uint16_t ki;

	if (len < EAPOL_MIN_KEY_LEN || eapol[1] != EAPOL_TYPE_KEY) {
		return 0;
	}

	ki = sys_get_be16(&eapol[EAPOL_KEY_INFO_OFF]);

	if ((ki & EAPOL_KI_INSTALL) == 0) {
		return 0;
	}

	return (ki & EAPOL_KI_SECURE) != 0 ? 4 : 2;
}

static int bflb_wifi_send_eapol(struct net_pkt *pkt, size_t len)
{
	const struct net_eth_hdr *eth_hdr = (const struct net_eth_hdr *)pkt->frags->data;
	uint8_t *buf;
	void (*tx_cb)(void *opaque, bool is_success) = NULL;
	int eapol_msg;
	int ret;

	if (len > NET_ETH_MAX_FRAME_SIZE) {
		return -EINVAL;
	}

	if (eth_hdr->type != net_htons(NET_ETH_PTYPE_EAPOL)) {
		return 0;
	}

	buf = k_malloc(len);
	if (buf == NULL) {
		return -ENOMEM;
	}

	if (net_pkt_read(pkt, buf, len) != 0) {
		k_free(buf);
		return -EIO;
	}

	eapol_msg = bflb_wifi_eapol_msg_num(buf + sizeof(struct net_eth_hdr),
					    len - sizeof(struct net_eth_hdr));
	if (eapol_msg == 4) {
		k_sem_reset(&eapol_msg4_sem);
		tx_cb = eapol_msg4_tx_done;
	}

	ret = wl80211_output_raw(WL80211_VIF_STA, buf, len, 0, tx_cb, NULL);
	LOG_DBG("EAPOL TX: len=%zu msg=%d ret=%d", len, eapol_msg, ret);
	k_free(buf);
	if (ret != 0) {
		return -EIO;
	}

	return 0;
}

/*
 * TX: sem limits in-flight frames -> alloc WRAM struct tx_buf -> copy pkt
 * payload into WRAM -> submit to firmware. net_pkt is NOT retained -- ethernet_send frees it
 * immediately after we return. WRAM buf lives until firmware calls tx_done_cb.
 */
static int bflb_wifi_send(const struct device *dev, struct net_pkt *pkt)
{
	struct bflb_wifi_dev *wdev = dev->data;
	const size_t len = net_pkt_get_len(pkt);
	struct net_eth_hdr *eth_hdr;
	struct tx_buf *buf;
	uint8_t *payload;
	uint8_t vif;
	int rc;

	if (wdev == NULL) {
		return -ENETDOWN;
	}

	if (len < sizeof(struct net_eth_hdr)) {
		return -EINVAL;
	}
	eth_hdr = (struct net_eth_hdr *)pkt->frags->data;

	if (wl80211_sta_is_connected() == 0 && !wdev->ap_enabled) {
		return bflb_wifi_send_eapol(pkt, len);
	}

	if (k_sem_take(&tx_pending_sem, K_MSEC(BFLB_WIFI_TX_TIMEOUT_MS)) != 0) {
		STATS_TX_ERR(wdev);
		return -EAGAIN;
	}

	/* Group frames are not acknowledged, only track unicast failures */
	buf = tx_buf_alloc(len, data_tx_done,
			      net_eth_is_addr_multicast(&eth_hdr->dst) ? NULL : wdev);
	if (buf == NULL) {
		STATS_TX_ERR(wdev);
		k_sem_give(&tx_pending_sem);
		return -ENOMEM;
	}

	payload = buf->payload;

	if (pkt->frags->frags == NULL && pkt->frags->len >= len) {
		memcpy(payload, pkt->frags->data, len);
	} else if (net_pkt_read(pkt, payload, len) != 0) {
		STATS_TX_ERR(wdev);
		wl80211_platform_free_wram(buf);
		k_sem_give(&tx_pending_sem);
		return -EIO;
	}

	if (wdev->ap_enabled && eth_hdr->type == net_htons(NET_ETH_PTYPE_EAPOL)) {
		uint8_t *eapol_buf = k_malloc(len);

		if (eapol_buf == NULL) {
			wl80211_platform_free_wram(buf);
			k_sem_give(&tx_pending_sem);
			return -ENOMEM;
		}
		memcpy(eapol_buf, payload, len);
		wl80211_platform_free_wram(buf);
		k_sem_give(&tx_pending_sem);
		rc = wl80211_output_raw(WL80211_VIF_AP, eapol_buf, len, 0, NULL, NULL);
		k_free(eapol_buf);
		return rc != 0 ? -EIO : 0;
	}

	vif = wdev->ap_enabled ? WL80211_VIF_AP : WL80211_VIF_STA;

	rc = tx_buf_submit(vif, buf, len, 0);
	if (rc != 0) {
		STATS_TX_ERR(wdev);
		k_sem_give(&tx_pending_sem);
		return -EIO;
	}

	STATS_TX(wdev, eth_hdr, len);
	return 0;
}

static void bflb_wifi_iface_init(struct net_if *iface)
{
	struct bflb_wifi_dev *wdev = net_if_get_device(iface)->data;
	struct ethernet_context *eth_ctx = net_if_l2_data(iface);
	uint8_t mac[WIFI_MAC_ADDR_LEN] = {0};
#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_AP)
	struct wifi_nm_instance *nm;
	int i;
#endif

	wdev->iface = iface;

	if (platform_get_mac(WL80211_VIF_STA, mac) != 0) {
		LOG_ERR("Failed to read MAC address");
		return;
	}
	net_if_set_link_addr(iface, mac, WIFI_MAC_ADDR_LEN, NET_LINK_ETHERNET);

	eth_ctx->eth_if_type = L2_ETH_IF_TYPE_WIFI;
	net_if_carrier_off(iface);
	ethernet_init(iface);

#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_AP)
	nm = wifi_nm_get_instance("wifi_supplicant");

	if (nm != NULL) {
		wifi_nm_register_mgd_iface(nm, iface);
		for (i = 0; i < CONFIG_WIFI_NM_MAX_MANAGED_INTERFACES; i++) {
			if (nm->mgd_ifaces[i].iface == iface) {
				nm->mgd_ifaces[i].type = BIT(WIFI_TYPE_STA) | BIT(WIFI_TYPE_SAP);
				break;
			}
		}
	}
#endif
}

static enum ethernet_hw_caps bflb_wifi_get_capabilities(const struct device *dev,
							struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);
	return (enum ethernet_hw_caps)0;
}

static int bflb_wifi_init(const struct device *dev)
{
	struct bflb_wifi_dev *wdev = dev->data;
	int ret;

	k_work_init(&event_work, event_work_handler);
	k_work_init_delayable(&keepalive_work, keepalive_work_handler);
	k_mutex_init(&wdev->lock);

	ret = bflb_rf_init();
	if (ret != 0) {
		return ret;
	}

	wifi_task_create();
	ret = wifi_task_wait_ready(K_MSEC(BFLB_WIFI_MACSW_INIT_TIMEOUT_MS));
	if (ret != 0) {
		LOG_ERR("MAC SW task failed to start");
		return -ETIMEDOUT;
	}

	_wl80211_init();

	ret = wl80211_set_country_code(CONFIG_WIFI_BFLB_WIFI6_DEFAULT_COUNTRY);
	if (ret != 0) {
		LOG_WRN("Country code '%s' not found, using blob default",
			CONFIG_WIFI_BFLB_WIFI6_DEFAULT_COUNTRY);
	}

	bflb_wpa_supp_register_wpa_cbs();

	wdev->initialized = true;
	LOG_DBG("WiFi driver initialized");

	return 0;
}

static DEVICE_API(wifi_native, bflb_wifi_api) = {
	.wifi_iface.iface_api.init = bflb_wifi_iface_init,
	.wifi_iface.get_capabilities = bflb_wifi_get_capabilities,
	.wifi_iface.send = bflb_wifi_send,
	.wifi_mgmt_api = &bflb_wifi_mgmt_ops,
	.wifi_drv_ops = &bflb_wpa_supp_ops,
};

/* Public functions */

int bflb_wifi_wait_eapol_tx_done(k_timeout_t timeout)
{
	return k_sem_take(&eapol_msg4_sem, timeout);
}

void wl80211_post_event(int code1, int code2)
{
	struct bflb_wifi_event evt = {.code = code1, .value = code2};

	if (k_msgq_put(&wifi_event_msgq, &evt, K_NO_WAIT) != 0) {
		LOG_WRN("WiFi event queue full, event %d dropped", code1);
	}
	k_work_submit(&event_work);
}

void wl80211_post_event_with_mac(int code1, int code2, const uint8_t mac[WIFI_MAC_ADDR_LEN])
{
	struct bflb_wifi_event evt = {.code = code1, .value = code2};

	memcpy(evt.mac, mac, WIFI_MAC_ADDR_LEN);

	if (k_msgq_put(&wifi_event_msgq, &evt, K_NO_WAIT) != 0) {
		LOG_WRN("WiFi event queue full, event %d dropped", code1);
	}
	k_work_submit(&event_work);
}

/*
 * RX: firmware calls this from wifi task with frame in WRAM. We alloc a net_pkt, wram_copy
 * the Ethernet frame out of WRAM, then release the firmware buffer. net_pkt ownership passes
 * to the net stack via net_recv_data.
 */
void wl80211_tcpip_input(uint8_t vif_type, void *rxhdr, void *buf, uint32_t frm_len,
			 uint32_t status)
{
	struct bflb_wifi_dev *wdev = &wl80211_dev;
	const uint8_t *src = (const uint8_t *)buf;
	size_t remaining = frm_len;
	struct net_buf *frag;
	struct net_pkt *pkt;
	size_t chunk;

	ARG_UNUSED(vif_type);
	ARG_UNUSED(status);

	if (wdev->iface == NULL || frm_len < sizeof(struct net_eth_hdr) ||
	    frm_len > NET_ETH_MAX_FRAME_SIZE) {
		wl80211_mac_rx_free(rxhdr);
		return;
	}

	if (((const struct net_eth_hdr *)buf)->type == net_htons(NET_ETH_PTYPE_EAPOL)) {
		LOG_DBG("tcpip_input EAPOL: vif=%u len=%u", vif_type, frm_len);
	}

	pkt = net_pkt_rx_alloc_with_buffer(wdev->iface, frm_len, AF_UNSPEC, 0, K_NO_WAIT);
	if (pkt == NULL) {
		wl80211_mac_rx_free(rxhdr);
		return;
	}

	for (frag = pkt->frags; frag != NULL && remaining > 0; frag = frag->frags) {
		chunk = MIN(remaining, net_buf_tailroom(frag));

		wram_copy(frag->data, src, chunk);
		net_buf_add(frag, chunk);
		src += chunk;
		remaining -= chunk;
	}
	wl80211_mac_rx_free(rxhdr);

	STATS_RX(wdev, (struct net_eth_hdr *)pkt->frags->data, frm_len);

	if (net_recv_data(wdev->iface, pkt) != 0) {
		net_pkt_unref(pkt);
	}
}

/* TX for control frames (EAPOL). Bypasses sem/backpressure -- uses WRAM alloc */
int wl80211_output_raw(uint8_t vif_type, void *buffer, uint16_t len, unsigned int flags,
		       void (*cb)(void *opaque, bool is_success), void *opaque)
{
	struct tx_buf *buf;

	buf = tx_buf_alloc(len, cb, opaque);
	if (buf == NULL) {
		return -ENOMEM;
	}

	memcpy(&buf->payload, buffer, len);

	return tx_buf_submit(vif_type, buf, len, flags);
}

NET_DEVICE_DT_INST_DEFINE(0, bflb_wifi_init, NULL, &wl80211_dev, NULL, CONFIG_WIFI_INIT_PRIORITY,
			  &bflb_wifi_api, ETHERNET_L2, NET_L2_GET_CTX_TYPE(ETHERNET_L2),
			  NET_ETH_MTU);

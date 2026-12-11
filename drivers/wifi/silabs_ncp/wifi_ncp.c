/*
 * Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Wi-Fi station running on a Silicon Labs network co-processor.
 * Ethernet frames and the commands of the network processor are exchanged on
 * two CPC endpoints of the "silabs,ncp" parent device.
 */

#define DT_DRV_COMPAT silabs_ncp_wifi

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/mfd/silabs_ncp.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi_nm.h>
#include <zephyr/random/random.h>

#include "wifi_ncp.h"
#include "wifi_ncp_ps.h"
#include "wifi_ncp_scan.h"
#include "wifi_ncp_sta.h"
#include "wifi_ncp_supp.h"

LOG_MODULE_REGISTER(wifi_silabs_ncp, CONFIG_WIFI_LOG_LEVEL);

/* Time given to the co-processor to report it is ready, once the endpoints are
 * connected
 */
#define WIFI_NCP_CARD_READY_TIMEOUT K_SECONDS(5)

#define WIFI_NCP_CONNECT_TIMEOUT K_SECONDS(5)
/* A frame slot is released when the co-processor acknowledges the frame, at
 * the pace of the bus: waiting for one is flow control. The timeout only
 * guards against a co-processor that stopped acknowledging, so it is long.
 */
#define WIFI_NCP_DATA_TX_TIMEOUT K_SECONDS(3)

BUILD_ASSERT(CONFIG_WIFI_SILABS_NCP_INIT_PRIORITY < CONFIG_NET_INIT_PRIO,
	     "The driver must be initialized before the network interfaces");
/* The receive slots are handed to CPC as the buffer descriptor followed by
 * its data
 */
BUILD_ASSERT(offsetof(struct wifi_ncp_data_rx_slot, data) ==
	     offsetof(struct wifi_ncp_data_rx_slot, buf) + sizeof(sl_cpc_buf_t));
BUILD_ASSERT(offsetof(struct wifi_ncp_mgmt_rx_slot, data) ==
	     offsetof(struct wifi_ncp_mgmt_rx_slot, buf) + sizeof(sl_cpc_buf_t));

/* Events common to both endpoints. The endpoints are connected once for all
 * during the device initialization: losing one is fatal.
 */
static void wifi_ncp_ep_link_event(const struct device *dev, sl_cpc_ep_t *ep,
				   sl_cpc_ep_event_type_t type, const sl_cpc_ep_event_t *event)
{
	struct wifi_ncp_data *data = dev->data;

	switch (type) {
	case SL_CPC_EP_EVENT_CONNECTED:
		LOG_INF("%s: endpoint %u connected", dev->name, sl_cpc_ep_get_id(ep));
		k_sem_give(&data->connected);
		break;
	case SL_CPC_EP_EVENT_CLOSED:
		LOG_ERR("%s: endpoint %u closed", dev->name, sl_cpc_ep_get_id(ep));
		net_if_carrier_off(data->iface);
		break;
	case SL_CPC_EP_EVENT_ERROR:
		LOG_ERR("%s: endpoint %u error: %d", dev->name, sl_cpc_ep_get_id(ep),
			event->error.status);
		net_if_carrier_off(data->iface);
		break;
	default:
		break;
	}
}

static void wifi_ncp_mgmt_rx(const struct device *dev, const uint8_t *frame, size_t len);

/* Handle the received management frames in order, on the work queue, then
 * give the buffers back to CPC.
 */
static void wifi_ncp_mgmt_rx_work(struct k_work *work)
{
	struct wifi_ncp_data *data = CONTAINER_OF(work, struct wifi_ncp_data, mgmt_rx_work);
	const struct device *dev = data->dev;
	struct wifi_ncp_mgmt_rx_slot *slot;
	int status;

	while ((slot = k_fifo_get(&data->mgmt_rx_pending, K_NO_WAIT))) {
		wifi_ncp_mgmt_rx(dev, slot->buf.ptr, slot->buf.len);

		status = sl_cpc_ep_push_recv_buf(&data->mgmt_ep, &slot->buf);
		if (status) {
			LOG_ERR("%s: mgmt: buffer lost: %d", dev->name, status);
		}
	}
}

/* Name of a frame of the management endpoint, for the traces. The direction
 * tells apart the frames sharing an identifier.
 */
static const char *wifi_ncp_nwp_name(uint8_t id, uint8_t dir)
{
	static const struct {
		uint8_t id;
		uint8_t dirs;
		const char *name;
	} names[] = {
#define WIFI_NCP_FRAME_NAME(name, id, dirs) { id, dirs, #name },
		WIFI_NCP_FRAMES(WIFI_NCP_FRAME_NAME)
#undef WIFI_NCP_FRAME_NAME
	};

	for (size_t i = 0; i < ARRAY_SIZE(names); i++) {
		if (names[i].id == id && (names[i].dirs & dir)) {
			return names[i].name;
		}
	}

	return "?";
}

int wifi_ncp_nwp_send(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
		      const void *head, size_t head_len, const void *body, size_t body_len)
{
	const struct wifi_ncp_config *cfg = dev->config;
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_mgmt_tx_slot *slot;
	struct wifi_ncp_nwp_hdr *desc;
	size_t len = sizeof(struct wifi_ncp_nwp_hdr) + head_len + body_len;
	int status;
	int ret;

	if (len > WIFI_NCP_MGMT_MTU) {
		return -EMSGSIZE;
	}

	ret = k_mem_slab_alloc(cfg->mgmt_tx_slab, (void **)&slot, WIFI_NCP_CONNECT_TIMEOUT);
	if (ret < 0) {
		LOG_ERR("%s: no management TX slot", dev->name);
		return -ENOMEM;
	}

	desc = (struct wifi_ncp_nwp_hdr *)slot->data;
	memcpy(desc, hdr, sizeof(*desc));
	wifi_ncp_nwp_set_len(desc, head_len + body_len, WIFI_NCP_NWP_QUEUE_MGMT);
	if (head_len > 0) {
		memcpy(slot->data + sizeof(struct wifi_ncp_nwp_hdr), head, head_len);
	}
	if (body_len > 0) {
		memcpy(slot->data + sizeof(struct wifi_ncp_nwp_hdr) + head_len, body, body_len);
	}
	sl_cpc_buf_init(&slot->buf, slot->data, len);
	memset(&slot->frame, 0, sizeof(slot->frame));
	LOG_DBG("%s: mgmt tx: %s (0x%02x), %zu bytes", dev->name,
		wifi_ncp_nwp_name(hdr->command_id, WIFI_NCP_DIR_TX), hdr->command_id,
		head_len + body_len);
	status = sl_cpc_ep_send(&data->mgmt_ep, &slot->buf, &slot->frame, NULL);
	if (status) {
		LOG_ERR("%s: mgmt: send failed: %d", dev->name, status);
		k_mem_slab_free(cfg->mgmt_tx_slab, slot);
		return -EIO;
	}

	return 0;
}

int wifi_ncp_nwp_cmd(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr, const void *head,
		     size_t head_len, const void *body, size_t body_len, void *resp,
		     size_t *resp_size)
{
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_cmd *cmd = &data->cmd;
	int ret;

	k_mutex_lock(&cmd->lock, K_FOREVER);

	cmd->id = hdr->command_id;
	cmd->status = 0;
	cmd->resp = resp;
	cmd->resp_size = resp ? *resp_size : 0;
	k_sem_reset(&cmd->done);
	cmd->pending = true;

	ret = wifi_ncp_nwp_send(dev, hdr, head, head_len, body, body_len);
	if (!ret && k_sem_take(&cmd->done, K_MSEC(CONFIG_WIFI_SILABS_NCP_CMD_TIMEOUT_MS))) {
		LOG_ERR("%s: %s (0x%02x): no confirmation", dev->name,
			wifi_ncp_nwp_name(hdr->command_id, WIFI_NCP_DIR_TX), hdr->command_id);
		ret = -ETIMEDOUT;
	}

	/* A confirmation arriving after the timeout would be matched against
	 * a command that is over; the co-processor is not expected to be that
	 * late.
	 */
	cmd->pending = false;

	if (!ret) {
		ret = cmd->status;
		if (resp_size) {
			*resp_size = cmd->resp_size;
		}
	}

	k_mutex_unlock(&cmd->lock);

	return ret;
}

/* Deliver a confirmation to the command waiting for it, if any */
static bool wifi_ncp_cmd_confirm(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
				 const uint8_t *payload, size_t len)
{
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_cmd *cmd = &data->cmd;

	if (!cmd->pending || cmd->id != hdr->command_id) {
		return false;
	}

	cmd->status = wifi_ncp_nwp_status(hdr);
	cmd->resp_size = MIN(len, cmd->resp_size);
	memcpy(cmd->resp, payload, cmd->resp_size);
	cmd->pending = false;
	k_sem_give(&cmd->done);

	return true;
}

static void wifi_ncp_card_ready(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
				const uint8_t *frame, size_t len)
{
	struct wifi_ncp_data *data = dev->data;

	ARG_UNUSED(hdr);
	ARG_UNUSED(frame);
	ARG_UNUSED(len);

	LOG_DBG("%s: network processor ready", dev->name);
	k_sem_give(&data->card_ready);
}

/* Confirmations of the deferred commands and indications */
static const struct {
	uint8_t id;
	void (*fn)(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
		   const uint8_t *frame, size_t len);
} wifi_ncp_rx_handlers[] = {
	{ WIFI_NCP_IND_CARD_READY, wifi_ncp_card_ready },
	{ WIFI_NCP_IND_ON_AIR_MGMT_PKT, wifi_ncp_scan_add },
	{ WIFI_NCP_CMD_SCAN, wifi_ncp_scan_done },
	{ WIFI_NCP_CMD_JOIN, wifi_ncp_join_status },
	{ WIFI_NCP_IND_ON_AIR_MGMT, wifi_ncp_auth_rx },
	{ WIFI_NCP_IND_TX_STATUS, wifi_ncp_tx_status },
	{ WIFI_NCP_CMD_SET_KEYS, wifi_ncp_set_keys_failed },
};

static void wifi_ncp_mgmt_rx(const struct device *dev, const uint8_t *frame, size_t len)
{
	const struct wifi_ncp_nwp_hdr *hdr = (const struct wifi_ncp_nwp_hdr *)frame;
	const uint8_t *payload;
	size_t payload_len;

	if (len < sizeof(*hdr) || len < sizeof(*hdr) + hdr->ext_desc_size) {
		LOG_WRN("%s: short management frame (%u bytes)", dev->name, len);
		return;
	}
	/* The extended descriptor is not used */
	payload = frame + sizeof(*hdr) + hdr->ext_desc_size;
	payload_len = len - sizeof(*hdr) - hdr->ext_desc_size;

	/* EAPOL frames arrive on the management endpoint, as data frames */
	if (wifi_ncp_nwp_queue(hdr) == WIFI_NCP_NWP_QUEUE_DATA) {
		LOG_DBG("%s: mgmt rx: data frame, %zu bytes", dev->name, payload_len);
		wifi_ncp_eth_recv(dev, payload, payload_len);
		return;
	}
	LOG_DBG("%s: mgmt rx: %s (0x%02x), status 0x%04x, %zu bytes", dev->name,
		wifi_ncp_nwp_name(hdr->command_id, WIFI_NCP_DIR_RX), hdr->command_id,
		wifi_ncp_nwp_status(hdr), payload_len);

	if (wifi_ncp_cmd_confirm(dev, hdr, payload, payload_len)) {
		return;
	}

	for (size_t i = 0; i < ARRAY_SIZE(wifi_ncp_rx_handlers); i++) {
		if (wifi_ncp_rx_handlers[i].id == hdr->command_id) {
			wifi_ncp_rx_handlers[i].fn(dev, hdr, payload, payload_len);
			return;
		}
	}
	LOG_WRN("%s: unhandled frame %s (0x%02x), status 0x%04x, %zu bytes", dev->name,
		wifi_ncp_nwp_name(hdr->command_id, WIFI_NCP_DIR_RX), hdr->command_id,
		wifi_ncp_nwp_status(hdr), payload_len);
}

/* Runs in the CPC context: keep it short */
static void wifi_ncp_mgmt_ep_event(sl_cpc_ep_t *ep, sl_cpc_ep_event_type_t type,
				   const sl_cpc_ep_event_t *event, void *arg)
{
	const struct device *dev = arg;
	const struct wifi_ncp_config *cfg = dev->config;
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_mgmt_rx_slot *rx;
	struct wifi_ncp_mgmt_tx_slot *tx;

	switch (type) {
	case SL_CPC_EP_EVENT_RECV:
		rx = CONTAINER_OF(event->recv.buf, struct wifi_ncp_mgmt_rx_slot, buf);
		k_fifo_put(&data->mgmt_rx_pending, rx);
		k_work_submit_to_queue(&data->wq, &data->mgmt_rx_work);
		break;
	case SL_CPC_EP_EVENT_SEND_DONE:
		if (event->send_done.status) {
			LOG_ERR("%s: mgmt: send failed: %d",
				dev->name, event->send_done.status);
		}
		tx = CONTAINER_OF(event->send_done.frame, struct wifi_ncp_mgmt_tx_slot, frame);
		k_mem_slab_free(cfg->mgmt_tx_slab, tx);
		break;
	default:
		wifi_ncp_ep_link_event(dev, ep, type, event);
		break;
	}
}

void wifi_ncp_eth_recv(const struct device *dev, const uint8_t *frame, size_t len)
{
	struct wifi_ncp_data *data = dev->data;
	struct net_pkt *pkt;

	pkt = net_pkt_rx_alloc_with_buffer(data->iface, len, AF_UNSPEC, 0, K_NO_WAIT);
	if (!pkt) {
		LOG_DBG("%s: no packet buffer, dropping %u bytes", dev->name, len);
		return;
	}

	if (net_pkt_write(pkt, frame, len) < 0) {
		LOG_ERR("%s: packet write failed", dev->name);
		net_pkt_unref(pkt);
		return;
	}

	if (net_recv_data(data->iface, pkt) < 0) {
		LOG_DBG("%s: packet rejected by the stack", dev->name);
		net_pkt_unref(pkt);
	}
}

/* Hand a received data frame to the network stack. The data endpoint carries
 * bare Ethernet frames, without the descriptor of the management endpoint.
 * The CPC buffer is given back to the endpoint whatever the outcome.
 */
static void wifi_ncp_data_recv(const struct device *dev, const sl_cpc_buf_t *buf)
{
	if (buf->len < sizeof(struct net_eth_hdr)) {
		LOG_WRN("%s: short data frame (%u bytes), dropping", dev->name, buf->len);
		return;
	}
	wifi_ncp_eth_recv(dev, buf->ptr, buf->len);
}

static void wifi_ncp_data_ep_event(sl_cpc_ep_t *ep, sl_cpc_ep_event_type_t type,
				   const sl_cpc_ep_event_t *event, void *arg)
{
	const struct device *dev = arg;
	const struct wifi_ncp_config *cfg = dev->config;
	struct wifi_ncp_data_tx_slot *tx;
	int status;

	switch (type) {
	case SL_CPC_EP_EVENT_RECV:
		wifi_ncp_data_recv(dev, event->recv.buf);
		status = sl_cpc_ep_push_recv_buf(ep, event->recv.buf);
		if (status) {
			LOG_ERR("%s: data: buffer lost: %d", dev->name, status);
		}
		break;
	case SL_CPC_EP_EVENT_SEND_DONE:
		if (event->send_done.status) {
			LOG_ERR("%s: data: send failed: %d",
				dev->name, event->send_done.status);
		}
		tx = CONTAINER_OF(event->send_done.frame, struct wifi_ncp_data_tx_slot, frame);
		k_mem_slab_free(cfg->data_tx_slab, tx);
		break;
	default:
		wifi_ncp_ep_link_event(dev, ep, type, event);
		break;
	}
}

static int wifi_ncp_ep_open(const struct device *dev, sl_cpc_ep_t *ep, uint8_t id, uint16_t rx_size,
			    sl_cpc_buf_t *bufs, size_t stride, size_t count,
			    sl_cpc_ep_event_cb_t *cb)
{
	const struct wifi_ncp_config *cfg = dev->config;
	int status;

	status = sl_cpc_ep_init(ep, id, rx_size, cb, (void *)dev);
	if (status) {
		LOG_ERR("%s: endpoint %u init failed: %d", dev->name, id, status);
		return -EIO;
	}

	for (size_t i = 0; i < count; i++) {
		sl_cpc_buf_t *buf = (sl_cpc_buf_t *)((uint8_t *)bufs + i * stride);

		sl_cpc_buf_init(buf, buf + 1, rx_size);
		status = sl_cpc_ep_push_recv_buf(ep, buf);
		if (status) {
			LOG_ERR("%s: endpoint %u buffer rejected: %d",
				dev->name, id, status);
			sl_cpc_ep_deinit(ep);
			return -EIO;
		}
	}

	status = sl_cpc_ep_connect(ep, mfd_silabs_ncp_cpc_bus(cfg->parent));
	if (status) {
		LOG_ERR("%s: endpoint %u connect failed: %d",
			dev->name, id, status);
		sl_cpc_ep_deinit(ep);
		return -EIO;
	}

	return 0;
}

static void wifi_ncp_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_ncp_config *cfg = dev->config;
	struct wifi_ncp_data *data = dev->data;
	struct ethernet_context *eth_ctx = net_if_l2_data(iface);
	uint8_t mac[NET_ETH_ADDR_LEN];

	data->iface = iface;

	/* The address of the co-processor, else the devicetree one, else a
	 * locally administered one
	 */
	static const uint8_t no_mac[NET_ETH_ADDR_LEN];

	if (memcmp(data->mac, no_mac, sizeof(no_mac))) {
		memcpy(mac, data->mac, sizeof(mac));
	} else if (net_eth_mac_load(&cfg->mac, mac) < 0) {
		sys_rand_get(mac, sizeof(mac));
		mac[0] &= ~0x01U;
		mac[0] |= 0x02U;
	}
	net_if_set_link_addr(iface, mac, sizeof(mac), NET_LINK_ETHERNET);

	eth_ctx->eth_if_type = L2_ETH_IF_TYPE_WIFI;
	ethernet_init(iface);

	/* The co-processor is reachable, there is no L2 until associated */
	net_if_carrier_on(iface);
	net_if_dormant_on(iface);
}

static enum ethernet_hw_caps wifi_ncp_get_capabilities(const struct device *dev,
						       struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	return 0;
}

/* The Ethernet frame goes bare on the data endpoint. It is copied: CPC needs
 * a contiguous, aligned payload that stays valid until the send-done event,
 * while the packet is released by the caller on return.
 */
static int wifi_ncp_send(const struct device *dev, struct net_pkt *pkt)
{
	const struct wifi_ncp_config *cfg = dev->config;
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_data_tx_slot *slot;
	size_t len = net_pkt_get_len(pkt);
	int status;
	int ret;

	if (len > NET_ETH_MAX_FRAME_SIZE) {
		return -EMSGSIZE;
	}

	/* The sender is a thread: wait for a slot rather than drop the packet */
	ret = k_mem_slab_alloc(cfg->data_tx_slab, (void **)&slot, WIFI_NCP_DATA_TX_TIMEOUT);
	if (ret < 0) {
		LOG_ERR("%s: no TX slot, the co-processor stopped acknowledging frames",
			dev->name);
		return -ENOMEM;
	}

	net_pkt_cursor_init(pkt);
	ret = net_pkt_read(pkt, slot->data, len);
	if (ret < 0) {
		k_mem_slab_free(cfg->data_tx_slab, slot);
		return ret;
	}

	sl_cpc_buf_init(&slot->buf, slot->data, len);
	memset(&slot->frame, 0, sizeof(slot->frame));
	status = sl_cpc_ep_send(&data->data_ep, &slot->buf, &slot->frame, NULL);
	if (status) {
		LOG_ERR("%s: send failed: %d", dev->name, status);
		k_mem_slab_free(cfg->data_tx_slab, slot);
		return -EIO;
	}

	return 0;
}

static uint32_t wifi_ncp_get_iface_caps(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	return BIT(WIFI_TYPE_STA);
}

static int wifi_ncp_iface_status(const struct device *dev, struct net_if *iface,
				 struct wifi_iface_status *status)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	memset(status, 0, sizeof(*status));
	status->state = WIFI_STATE_DISCONNECTED;
	status->iface_mode = WIFI_MODE_INFRA;
	status->band = WIFI_FREQ_BAND_UNKNOWN;

	return 0;
}

/* The co-processor is reachable: start the network processor, wait for it to
 * be ready, configure it as a dual band station and learn its MAC address.
 * The sequence is the one of the WiseConnect host SDK. A failure reported by
 * the network processor is logged and leaves the device usable, as the
 * firmware is still evolving.
 */
static int wifi_ncp_nwp_init(const struct device *dev)
{
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_nwp_hdr hdr;
	sl_wifi_system_boot_configuration_t boot = {
		.vif_type = SLI_VIF_TYPE_STA,
		.feature_bit_map = SL_WIFI_FEAT_AGGREGATION,
		.custom_feature_bit_map = SL_WIFI_SYSTEM_CUSTOM_FEAT_EXTENSION_VALID,
		/* Required by the WPA3 modes */
		.ext_custom_feature_bit_map = SL_WIFI_EXT_FEAT_IEEE_80211W,
	};
	/* The fields are reserved, or ignored in station mode */
	sli_wifi_feature_frame_request_t features = { };
	sl_wifi_band_mode_t band = IS_ENABLED(CONFIG_WIFI_SILABS_NCP_BAND_5GHZ)
				   ? SL_WIFI_BAND_MODE_5GHZ
				   : SL_WIFI_BAND_MODE_2_4GHZ;
	sli_wifi_set_region_request_t region = {
		.set_region_code_from_user_cmd = SET_REGION_CODE_FROM_USER,
		.region_code = SL_WIFI_DEFAULT_REGION,
	};
	/* One or two addresses, when the processor also runs an access point */
	uint8_t mac[2 * NET_ETH_ADDR_LEN];
	size_t mac_len = sizeof(mac);
	uint8_t region_code;
	size_t region_len = sizeof(region_code);
	const struct {
		uint8_t id;
		const void *req;
		size_t req_len;
		void *resp;
		size_t *resp_len;
	} steps[] = {
		{ WIFI_NCP_CMD_BOOT_CONFIG, &boot, sizeof(boot), NULL, NULL },
		{ WIFI_NCP_CMD_FEATURE_FRAME, &features, sizeof(features), NULL, NULL },
		{ WIFI_NCP_CMD_BAND, &band, sizeof(band), NULL, NULL },
		{ WIFI_NCP_CMD_INIT, NULL, 0, mac, &mac_len },
		{ WIFI_NCP_CMD_SET_REGION, &region, sizeof(region), &region_code, &region_len },
	};
	int ret;

	/* The ready indication answers this frame */
	memset(&hdr, 0, sizeof(hdr));
	hdr.command_id = WIFI_NCP_CMD_NWP_INIT;
	ret = wifi_ncp_nwp_send(dev, &hdr, NULL, 0, NULL, 0);
	if (ret) {
		return ret;
	}
	if (k_sem_take(&data->card_ready, WIFI_NCP_CARD_READY_TIMEOUT) != 0) {
		LOG_WRN("%s: no ready indication from the network processor", dev->name);
	}

	for (size_t i = 0; i < ARRAY_SIZE(steps); i++) {
		memset(&hdr, 0, sizeof(hdr));
		hdr.command_id = steps[i].id;
		ret = wifi_ncp_nwp_cmd(dev, &hdr, steps[i].req, steps[i].req_len, NULL, 0,
				       steps[i].resp, steps[i].resp_len);
		if (ret < 0) {
			return ret;
		}
		if (ret > 0) {
			LOG_WRN("%s: %s (0x%02x) failed: 0x%04x", dev->name,
				wifi_ncp_nwp_name(steps[i].id, WIFI_NCP_DIR_TX), steps[i].id, ret);
			return 0;
		}
	}

	if (mac_len < NET_ETH_ADDR_LEN) {
		LOG_WRN("%s: init returned no MAC address", dev->name);
	} else {
		memcpy(data->mac, mac, NET_ETH_ADDR_LEN);
		LOG_INF("%s: MAC %02x:%02x:%02x:%02x:%02x:%02x", dev->name, data->mac[0],
			data->mac[1], data->mac[2], data->mac[3], data->mac[4], data->mac[5]);
	}
	if (region_len == sizeof(region_code)) {
		data->sta.region = region_code;
		LOG_DBG("%s: region %u", dev->name, region_code);
	}

	return 0;
}

/* Open both endpoints and wait for their connection: the device is ready only
 * when the co-processor answers.
 */
static int wifi_ncp_init(const struct device *dev)
{
	const struct wifi_ncp_config *cfg = dev->config;
	struct wifi_ncp_data *data = dev->data;
	const struct k_work_queue_config wq_cfg = {
		.name = dev->name,
	};
	int ret;

	data->dev = dev;
	k_sem_init(&data->connected, 0, 2);
	k_sem_init(&data->card_ready, 0, 1);
	k_fifo_init(&data->mgmt_rx_pending);
	k_work_init(&data->mgmt_rx_work, wifi_ncp_mgmt_rx_work);
	k_mutex_init(&data->cmd.lock);
	k_sem_init(&data->cmd.done, 0, 1);
	k_mutex_init(&data->sta.lock);
	k_mutex_init(&data->ps.lock);

	if (!device_is_ready(cfg->parent)) {
		LOG_ERR("%s: co-processor not ready", dev->name);
		return -ENODEV;
	}

	k_work_queue_init(&data->wq);
	k_work_queue_start(&data->wq, data->wq_stack, K_KERNEL_STACK_SIZEOF(data->wq_stack),
			   K_PRIO_PREEMPT(CONFIG_WIFI_SILABS_NCP_WQ_PRIORITY), &wq_cfg);

	ret = wifi_ncp_ep_open(dev, &data->mgmt_ep, WIFI_NCP_MGMT_EP_ID, WIFI_NCP_MGMT_MTU,
			       &data->mgmt_rx[0].buf, sizeof(data->mgmt_rx[0]),
			       ARRAY_SIZE(data->mgmt_rx), wifi_ncp_mgmt_ep_event);
	if (ret < 0) {
		return ret;
	}

	ret = wifi_ncp_ep_open(dev, &data->data_ep, WIFI_NCP_DATA_EP_ID, WIFI_NCP_DATA_MTU,
			       &data->data_rx[0].buf, sizeof(data->data_rx[0]),
			       ARRAY_SIZE(data->data_rx), wifi_ncp_data_ep_event);
	if (ret < 0) {
		sl_cpc_ep_close(&data->mgmt_ep);
		return ret;
	}

	for (int i = 0; i < 2; i++) {
		if (k_sem_take(&data->connected, WIFI_NCP_CONNECT_TIMEOUT)) {
			LOG_ERR("%s: endpoint connection timed out", dev->name);
			sl_cpc_ep_close(&data->data_ep);
			sl_cpc_ep_close(&data->mgmt_ep);
			return -ETIMEDOUT;
		}
	}

	return wifi_ncp_nwp_init(dev);
}

/* Operations the Zephyr supplicant calls on the driver */
static const struct zep_wpa_supp_dev_ops wifi_ncp_supp_ops = {
	.init = wifi_ncp_supp_init,
	.deinit = wifi_ncp_supp_deinit,
	.get_capa = wifi_ncp_supp_get_capa,
	.get_wiphy = wifi_ncp_supp_get_wiphy,
	.scan2 = wifi_ncp_sta_scan,
	.scan_abort = wifi_ncp_sta_scan_abort,
	.get_scan_results2 = wifi_ncp_sta_get_scan_results,
	.associate = wifi_ncp_sta_associate,
	.deauthenticate = wifi_ncp_sta_deauthenticate,
	.set_key = wifi_ncp_sta_set_key,
	.set_supp_port = wifi_ncp_sta_set_supp_port,
	.tx_control_port = wifi_ncp_sta_tx_control_port,
	.signal_poll = wifi_ncp_sta_signal_poll,
	.get_conn_info = wifi_ncp_sta_get_conn_info,
	.send_mlme = wifi_ncp_sta_send_mlme,
	.send_external_auth_status = wifi_ncp_sta_send_external_auth_status,
};

static const struct wifi_mgmt_ops wifi_ncp_mgmt_ops = {
	.scan = wifi_ncp_sta_mgmt_scan,
	.iface_status = wifi_ncp_iface_status,
	.get_iface_caps = wifi_ncp_get_iface_caps,
	.set_power_save = wifi_ncp_ps_set,
	.get_power_save_config = wifi_ncp_ps_get_config,
};

static const struct net_wifi_mgmt_offload wifi_ncp_api = {
	.wifi_iface.iface_api.init = wifi_ncp_iface_init,
	.wifi_iface.get_capabilities = wifi_ncp_get_capabilities,
	.wifi_iface.send = wifi_ncp_send,
	.wifi_mgmt_api = &wifi_ncp_mgmt_ops,
	.wifi_drv_ops = &wifi_ncp_supp_ops,
};

#define WIFI_NCP_DEFINE(inst)                                                                      \
	K_MEM_SLAB_DEFINE_STATIC(wifi_ncp_data_tx_slab##inst,                                      \
				 sizeof(struct wifi_ncp_data_tx_slot),                             \
				 CONFIG_WIFI_SILABS_NCP_DATA_TX_COUNT, SL_CPC_BUF_MIN_ALIGNMENT);  \
	K_MEM_SLAB_DEFINE_STATIC(wifi_ncp_mgmt_tx_slab##inst,                                      \
				 sizeof(struct wifi_ncp_mgmt_tx_slot),                             \
				 CONFIG_WIFI_SILABS_NCP_MGMT_TX_COUNT, SL_CPC_BUF_MIN_ALIGNMENT);  \
	/* The other power save settings default to zero: off, legacy, DTIM wakeup */              \
	static struct wifi_ncp_data wifi_ncp_data##inst = {                                        \
		.ps.params.listen_interval = WIFI_NCP_PS_LISTEN_INTERVAL_DEFAULT,                  \
	};                                                                                         \
	static const struct wifi_ncp_config wifi_ncp_config##inst = {                              \
		.parent = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                     \
		.mac = NET_ETH_MAC_DT_INST_CONFIG_INIT(inst),                                      \
		.data_tx_slab = &wifi_ncp_data_tx_slab##inst,                                      \
		.mgmt_tx_slab = &wifi_ncp_mgmt_tx_slab##inst,                                      \
	};                                                                                         \
	NET_DEVICE_DT_INST_DEFINE(inst, wifi_ncp_init, NULL, &wifi_ncp_data##inst,                 \
				  &wifi_ncp_config##inst, CONFIG_WIFI_SILABS_NCP_INIT_PRIORITY,    \
				  &wifi_ncp_api, ETHERNET_L2, NET_L2_GET_CTX_TYPE(ETHERNET_L2),    \
				  NET_ETH_MTU);

DT_INST_FOREACH_STATUS_OKAY(WIFI_NCP_DEFINE)

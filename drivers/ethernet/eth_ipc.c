/*
 * Copyright (c) 2026 Mario Paja
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Point-to-point Ethernet between two cores over the IPC service: each frame
 * is one message on one IPC service endpoint. The backend (e.g. ICMsg over shared
 * memory and MBOX) does the handshake, the cache maintenance and the restart
 * detection; the carrier follows the endpoint binding.
 */

#define DT_DRV_COMPAT zephyr_ipc_ethernet

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/ipc/ipc_service.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(eth_ipc, CONFIG_ETHERNET_LOG_LEVEL);

struct eth_ipc_config {
	struct net_eth_mac_config mac_cfg;
	const struct device *ipc;
};

struct eth_ipc_data {
	const struct device *dev;
	struct net_if *iface;
	uint8_t mac[NET_ETH_ADDR_LEN];
	struct ipc_ept ept;
	struct ipc_ept_cfg ept_cfg;
	struct k_work bind_work;
	struct k_work rx_work;
	struct k_fifo rx_fifo;
	struct k_mutex tx_lock; /* tx_buf */
	uint8_t tx_buf[NET_ETH_MAX_FRAME_SIZE];
};

static void eth_ipc_bind(struct k_work *work)
{
	struct eth_ipc_data *data = CONTAINER_OF(work, struct eth_ipc_data, bind_work);
	const struct eth_ipc_config *cfg = data->dev->config;
	int ret = ipc_service_register_endpoint(cfg->ipc, &data->ept, &data->ept_cfg);

	if (ret < 0) {
		LOG_ERR("endpoint registration failed: %d", ret);
	}
}

static void eth_ipc_bound(void *priv)
{
	struct eth_ipc_data *data = priv;

	LOG_DBG("link up");
	net_if_carrier_on(data->iface);
}

static void eth_ipc_unbound(void *priv)
{
	struct eth_ipc_data *data = priv;

	LOG_DBG("link down");
	net_if_carrier_off(data->iface);
	/* register again to bind when the peer is back, outside the backend's callback */
	k_work_submit(&data->bind_work);
}

static void eth_ipc_rx(struct k_work *work)
{
	struct eth_ipc_data *data = CONTAINER_OF(work, struct eth_ipc_data, rx_work);
	struct net_pkt *pkt;

	while ((pkt = k_fifo_get(&data->rx_fifo, K_NO_WAIT)) != NULL) {
		if (net_recv_data(data->iface, pkt) < 0) {
			net_pkt_unref(pkt);
		}
	}
}

/* may run in an ISR (e.g. ICMsg without its work queue), where net_recv_data()
 * must not be called: no waiting, rx_work hands the frame to the stack
 */
static void eth_ipc_received(const void *buf, size_t len, void *priv)
{
	struct eth_ipc_data *data = priv;
	struct net_pkt *pkt;

	if (len > NET_ETH_MAX_FRAME_SIZE) {
		LOG_DBG("rx frame too long: %zu", len);
		return;
	}

	pkt = net_pkt_rx_alloc_with_buffer(data->iface, len, NET_AF_UNSPEC, 0, K_NO_WAIT);
	if (pkt == NULL) {
		LOG_DBG("rx frame dropped");
		return;
	}

	if (net_pkt_write(pkt, buf, len) != 0) {
		net_pkt_unref(pkt);
		return;
	}

	k_fifo_put(&data->rx_fifo, pkt);
	k_work_submit(&data->rx_work);
}

static int eth_ipc_send(const struct device *dev, struct net_pkt *pkt)
{
	struct eth_ipc_data *data = dev->data;
	size_t len = net_pkt_get_len(pkt);
	int ret;

	if (len > sizeof(data->tx_buf)) {
		return -EMSGSIZE;
	}

	k_mutex_lock(&data->tx_lock, K_FOREVER);
	ret = net_pkt_read(pkt, data->tx_buf, len);
	if (ret == 0) {
		ret = ipc_service_send(&data->ept, data->tx_buf, len);
	}
	k_mutex_unlock(&data->tx_lock);

	return (ret < 0) ? ret : 0;
}

static void eth_ipc_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	const struct eth_ipc_config *cfg = dev->config;
	struct eth_ipc_data *data = dev->data;
	int ret;

	data->iface = iface;
	net_if_set_link_addr(iface, data->mac, sizeof(data->mac), NET_LINK_ETHERNET);
	ethernet_init(iface);
	net_if_carrier_off(iface); /* until the endpoint is bound */

	ret = ipc_service_open_instance(cfg->ipc);
	if ((ret < 0) && (ret != -EALREADY)) {
		LOG_ERR("IPC instance open failed: %d", ret);
		return;
	}

	k_work_submit(&data->bind_work);
}

static enum ethernet_hw_caps eth_ipc_get_capabilities(const struct device *dev,
						       struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	/* point-to-point: every frame is delivered, i.e. always promiscuous */
	return ETHERNET_LINK_100BASE | ETHERNET_PROMISC_MODE;
}

static int eth_ipc_set_config(const struct device *dev, struct net_if *iface,
			      enum ethernet_config_type type,
			      const struct ethernet_config *config)
{
	struct eth_ipc_data *data = dev->data;

	ARG_UNUSED(iface);

	switch (type) {
	case ETHERNET_CONFIG_TYPE_PROMISC_MODE:
		return 0;
	case ETHERNET_CONFIG_TYPE_MAC_ADDRESS:
		memcpy(data->mac, config->mac_address.addr, sizeof(data->mac));
		net_if_set_link_addr(data->iface, data->mac, sizeof(data->mac),
				     NET_LINK_ETHERNET);
		return 0;
	default:
		return -ENOTSUP;
	}
}

static DEVICE_API(ethernet, eth_ipc_api) = {
	.iface_api.init = eth_ipc_iface_init,
	.get_capabilities = eth_ipc_get_capabilities,
	.set_config = eth_ipc_set_config,
	.send = eth_ipc_send,
};

static int eth_ipc_init(const struct device *dev)
{
	const struct eth_ipc_config *cfg = dev->config;
	struct eth_ipc_data *data = dev->data;

	data->dev = dev;
	k_work_init(&data->bind_work, eth_ipc_bind);
	k_work_init(&data->rx_work, eth_ipc_rx);
	k_fifo_init(&data->rx_fifo);
	k_mutex_init(&data->tx_lock);

	return net_eth_mac_load(&cfg->mac_cfg, data->mac);
}

#define ETH_IPC_DEFINE(n)                                                                          \
	IF_ENABLED(DT_NODE_HAS_COMPAT(DT_INST_PARENT(n), zephyr_ipc_icmsg),                        \
		   (BUILD_ASSERT(CONFIG_PBUF_RX_READ_BUF_SIZE >= NET_ETH_MAX_FRAME_SIZE,           \
				 "ICMsg stalls on frames larger than "                             \
				 "CONFIG_PBUF_RX_READ_BUF_SIZE, raise it and "                     \
				 "CONFIG_IPC_SERVICE_BACKEND_ICMSG_WQ_STACK_SIZE");))              \
	static struct eth_ipc_data eth_ipc_data_##n = {                                            \
		.ept_cfg = {                                                                       \
			.name = DT_INST_PROP(n, endpoint_name),                                    \
			.cb = {                                                                    \
				.bound = eth_ipc_bound,                                            \
				.unbound = eth_ipc_unbound,                                        \
				.received = eth_ipc_received,                                      \
			},                                                                         \
			.priv = &eth_ipc_data_##n,                                                 \
		},                                                                                 \
	};                                                                                         \
	static const struct eth_ipc_config eth_ipc_config_##n = {                                  \
		.mac_cfg = NET_ETH_MAC_DT_INST_CONFIG_INIT(n),                                     \
		.ipc = DEVICE_DT_GET(DT_INST_PARENT(n)),                                           \
	};                                                                                         \
	ETH_NET_DEVICE_DT_INST_DEFINE(n, eth_ipc_init, NULL, &eth_ipc_data_##n,                    \
				      &eth_ipc_config_##n, CONFIG_ETH_INIT_PRIORITY,               \
				      &eth_ipc_api, NET_ETH_MTU);

DT_INST_FOREACH_STATUS_OKAY(ETH_IPC_DEFINE)

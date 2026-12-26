/* pan_netdev.c - Bluetooth PAN network interface */

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/bluetooth/classic/pan.h>

#include "pan_internal.h"

#define LOG_LEVEL CONFIG_BT_PAN_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(bt_pan);

/*
 * pan_bind_lock serializes attach, detach (including carrier changes), and RX
 * handoff to the network stack.
 * pan_net_lock guards the binding pointers (pan->iface and ctx->pan) and is
 * held across interface TX, but never across net_if_carrier_on/off() or
 * net_recv_data(), which can take TCP connection locks that also call
 * pan_net_send().
 * Lock order: pan_bind_lock -> pan_net_lock -> host lock.
 */
static K_MUTEX_DEFINE(pan_bind_lock);
static K_MUTEX_DEFINE(pan_net_lock);

bool bt_pan_net_rx(struct bt_pan *pan, struct net_buf *buf)
{
	struct net_if *iface;
	struct net_pkt *pkt;
	int err;

	k_mutex_lock(&pan_bind_lock, K_FOREVER);

	iface = pan->iface;
	if (iface == NULL) {
		k_mutex_unlock(&pan_bind_lock);
		return false;
	}

	pkt = net_pkt_rx_alloc_with_buffer(iface, buf->len, NET_AF_UNSPEC, 0, K_NO_WAIT);
	if (pkt == NULL) {
		LOG_ERR("Dropping PAN RX packet: allocation failed (len %u)", buf->len);
		k_mutex_unlock(&pan_bind_lock);
		return true;
	}

	err = net_pkt_write(pkt, buf->data, buf->len);
	if (err != 0) {
		LOG_ERR("Dropping PAN RX packet: copy failed (%d)", err);
		net_pkt_unref(pkt);
		k_mutex_unlock(&pan_bind_lock);
		return true;
	}

	err = net_recv_data(iface, pkt);
	if (err < 0) {
		LOG_ERR("Dropping PAN RX packet: network stack rejected it (%d)", err);
		net_pkt_unref(pkt);
	}

	k_mutex_unlock(&pan_bind_lock);

	return true;
}

static int pan_net_send(const struct device *dev, struct net_pkt *pkt)
{
	struct bt_pan_net_context *ctx = dev->data;
	struct net_buf *buf;
	size_t len;
	int err;

	/* Packet ownership stays with Ethernet L2 / net_if; do not unref here. */
	k_mutex_lock(&pan_net_lock, K_FOREVER);

	if (ctx->pan == NULL) {
		/* Expected while the interface has no carrier, so keep it quiet. */
		LOG_DBG("Dropping PAN TX packet: no PAN session");
		err = -ENETDOWN;
		goto unlock;
	}

	len = net_pkt_get_len(pkt);
	buf = bt_pan_alloc_buf(len);
	if (buf == NULL) {
		LOG_ERR("Dropping PAN TX packet: allocation failed (len %zu)", len);
		err = -ENOMEM;
		goto unlock;
	}

	err = net_pkt_read(pkt, buf->data, len);
	if (err != 0) {
		LOG_ERR("Dropping PAN TX packet: copy failed (%d)", err);
		net_buf_unref(buf);
		err = -EIO;
		goto unlock;
	}

	net_buf_add(buf, len);

	err = bt_pan_send(ctx->pan, buf);
	if (err != 0) {
		LOG_DBG("Dropping PAN TX packet: BNEP send failed (%d)", err);
		net_buf_unref(buf);
	}

unlock:
	k_mutex_unlock(&pan_net_lock);

	return err;
}

static void pan_net_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct bt_pan_net_context *ctx = dev->data;

	net_if_set_link_addr(iface, ctx->mac_addr, sizeof(ctx->mac_addr), NET_LINK_ETHERNET);
	ethernet_init(iface);

	/* No carrier until a BNEP channel is up, so nothing is queued for TX. */
	net_if_carrier_off(iface);
}

static enum ethernet_hw_caps pan_net_caps(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	return 0;
}

int bt_pan_net_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

DEVICE_API(ethernet, bt_pan_net_api) = {
	.iface_api.init = pan_net_iface_init,
	.get_capabilities = pan_net_caps,
	.send = pan_net_send,
};

struct net_if *bt_pan_net_get_iface(const struct device *dev)
{
	return net_if_lookup_by_dev(dev);
}

int bt_pan_net_attach(struct bt_pan *pan, struct net_if *iface)
{
	const struct device *dev;
	struct bt_pan_net_context *ctx;
	bt_addr_t bdaddr;
	int err = 0;

	bool carrier_on = false;

	if (pan == NULL || iface == NULL) {
		return -EINVAL;
	}

	dev = net_if_get_device(iface);
	if (dev == NULL || dev->api != &bt_pan_net_api) {
		return -EINVAL;
	}

	ctx = dev->data;

	k_mutex_lock(&pan_bind_lock, K_FOREVER);
	k_mutex_lock(&pan_net_lock, K_FOREVER);

	if (bt_pan_get_state(pan) != BT_PAN_STATE_CONNECTED) {
		err = -ENOTCONN;
		goto unlock_net;
	}

	if (pan->iface == iface && ctx->pan == pan) {
		goto unlock_net;
	}

	if ((ctx->pan != NULL) || (pan->iface != NULL)) {
		err = -EBUSY;
		goto unlock_net;
	}

	if (bnep_local_addr(&bdaddr) != 0) {
		err = -ENODEV;
		goto unlock_net;
	}

	/*
	 * BNEP compressed headers imply endpoint MACs equal to the Bluetooth
	 * device addresses, in Ethernet byte order. Use the controller BD_ADDR
	 * rather than the LE identity, which may be a static-random address.
	 */
	net_if_lock(iface);
	bnep_addr_to_mac(&bdaddr, ctx->mac_addr);
	net_if_set_link_addr(iface, ctx->mac_addr, sizeof(ctx->mac_addr), NET_LINK_ETHERNET);
	net_if_unlock(iface);

	pan->iface = iface;
	ctx->pan = pan;
	carrier_on = true;

unlock_net:
	k_mutex_unlock(&pan_net_lock);

	if (carrier_on) {
		net_if_carrier_on(iface);
	}

	k_mutex_unlock(&pan_bind_lock);

	return err;
}

void bt_pan_net_detach(struct bt_pan *pan)
{
	struct bt_pan_net_context *ctx;
	struct net_if *iface = NULL;
	bool carrier_off = false;

	if (pan == NULL) {
		return;
	}

	k_mutex_lock(&pan_bind_lock, K_FOREVER);
	k_mutex_lock(&pan_net_lock, K_FOREVER);

	iface = pan->iface;
	if (iface != NULL) {
		pan->iface = NULL;

		ctx = net_if_get_device(iface)->data;
		if (ctx->pan == pan) {
			ctx->pan = NULL;
			carrier_off = true;
		}
	}

	k_mutex_unlock(&pan_net_lock);

	if (carrier_off) {
		net_if_carrier_off(iface);
	}

	k_mutex_unlock(&pan_bind_lock);
}
